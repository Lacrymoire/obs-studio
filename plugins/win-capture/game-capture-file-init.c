#include <windows.h>
#include <string.h>
#include <strsafe.h>
#include <shlobj.h>
#include <aclapi.h>
#include <sddl.h>
#include <obs-module.h>
#include <util/windows/win-version.h>
#include <util/platform.h>
#include <util/c99defs.h>
#include <util/base.h>

/* ------------------------------------------------------------------------- */
/* helper funcs                                                              */

static bool has_elevation_internal()
{
	SID_IDENTIFIER_AUTHORITY sia = SECURITY_NT_AUTHORITY;
	PSID sid = NULL;
	BOOL elevated = false;
	BOOL success;

	success = AllocateAndInitializeSid(&sia, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0,
					   0, &sid);
	if (success && sid) {
		CheckTokenMembership(NULL, sid, &elevated);
		FreeSid(sid);
	}

	return elevated;
}

static bool has_elevation()
{
	static bool elevated = false;
	static bool initialized = false;
	if (!initialized) {
		elevated = has_elevation_internal();
		initialized = true;
	}

	return elevated;
}

static bool add_aap_perms(const wchar_t *dir)
{
	PSECURITY_DESCRIPTOR sd = NULL;
	SID *aap_sid = NULL;
	SID *bu_sid = NULL;
	PACL new_dacl1 = NULL;
	PACL new_dacl2 = NULL;
	bool success = false;

	PACL dacl;
	if (GetNamedSecurityInfoW(dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd) !=
	    ERROR_SUCCESS) {
		goto fail;
	}

	EXPLICIT_ACCESSW ea = {0};
	ea.grfAccessPermissions = GENERIC_READ | GENERIC_EXECUTE;
	ea.grfAccessMode = GRANT_ACCESS;
	ea.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
	ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;

	/* ALL_APP_PACKAGES */
	ConvertStringSidToSidW(L"S-1-15-2-1", &aap_sid);
	ea.Trustee.ptstrName = (wchar_t *)aap_sid;

	if (SetEntriesInAclW(1, &ea, dacl, &new_dacl1) != ERROR_SUCCESS) {
		goto fail;
	}

	ea.grfAccessPermissions = GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE;

	/* BUILTIN_USERS */
	ConvertStringSidToSidW(L"S-1-5-32-545", &bu_sid);
	ea.Trustee.ptstrName = (wchar_t *)bu_sid;

	DWORD s = SetEntriesInAclW(1, &ea, new_dacl1, &new_dacl2);
	if (s != ERROR_SUCCESS) {
		goto fail;
	}

	if (SetNamedSecurityInfoW((wchar_t *)dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, new_dacl2,
				  NULL) != ERROR_SUCCESS) {
		goto fail;
	}

	success = true;
fail:
	if (sd)
		LocalFree(sd);
	if (new_dacl1)
		LocalFree(new_dacl1);
	if (new_dacl2)
		LocalFree(new_dacl2);
	if (aap_sid)
		LocalFree(aap_sid);
	if (bu_sid)
		LocalFree(bu_sid);
	return success;
}

static inline bool file_exists(const wchar_t *path)
{
	WIN32_FIND_DATAW wfd;
	HANDLE h = FindFirstFileW(path, &wfd);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	FindClose(h);
	return true;
}

/* Frame-locked build: byte-for-byte comparison of two files (false when either
 * cannot be read).  Used to keep the %ProgramData% hook copy identical to the
 * one shipped with this build, see update_hook_file(). */
static bool files_identical(const wchar_t *a, const wchar_t *b)
{
	HANDLE ha = CreateFileW(a, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
				OPEN_EXISTING, 0, NULL);
	HANDLE hb = CreateFileW(b, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
				OPEN_EXISTING, 0, NULL);
	bool same = false;

	if (ha != INVALID_HANDLE_VALUE && hb != INVALID_HANDLE_VALUE) {
		LARGE_INTEGER sa, sb;
		if (GetFileSizeEx(ha, &sa) && GetFileSizeEx(hb, &sb) && sa.QuadPart == sb.QuadPart) {
			static BYTE ba[65536], bb[65536];
			DWORD na, nb;
			same = true;
			for (;;) {
				if (!ReadFile(ha, ba, sizeof(ba), &na, NULL) ||
				    !ReadFile(hb, bb, sizeof(bb), &nb, NULL) || na != nb) {
					same = false;
					break;
				}
				if (na == 0)
					break;
				if (memcmp(ba, bb, na) != 0) {
					same = false;
					break;
				}
			}
		}
	}

	if (ha != INVALID_HANDLE_VALUE)
		CloseHandle(ha);
	if (hb != INVALID_HANDLE_VALUE)
		CloseHandle(hb);
	return same;
}

/* Frame-locked build: copy src over dst when a program holds dst loaded.  Any
 * program that starts the Vulkan loader (a game, but also a background tool
 * such as Ollama) loads the %ProgramData% hook as the implicit layer, and a
 * loaded DLL cannot be overwritten (error 32).  It can be renamed, though: the
 * program keeps running on the renamed file and every process started after
 * this loads the new one.  Renamed copies are deleted at a later start, once
 * nothing holds them (remove_old_hook_files). */
static bool copy_over_busy_file(const wchar_t *src, const wchar_t *dst)
{
	wchar_t old[MAX_PATH];
	DWORD err;

	if (CopyFileW(src, dst, false)) {
		return true;
	}
	err = GetLastError();
	if (err != ERROR_SHARING_VIOLATION && err != ERROR_USER_MAPPED_FILE) {
		SetLastError(err);
		return false;
	}
	if (FAILED(StringCbPrintfW(old, sizeof(old), L"%s.old-%llu", dst, (unsigned long long)GetTickCount64())) ||
	    !MoveFileExW(dst, old, 0)) {
		SetLastError(err);
		return false;
	}
	if (!CopyFileW(src, dst, false)) {
		const DWORD err2 = GetLastError();
		MoveFileExW(old, dst, 0); /* put the old one back */
		SetLastError(err2);
		return false;
	}
	blog(LOG_INFO,
	     "frame-lock: %ls was held open by a running program (%lu); moved it aside to %ls and installed this "
	     "build's hook (programs already running keep the old one until they restart)",
	     dst, err, old);
	return true;
}

/* delete hook copies copy_over_busy_file moved aside, where nothing holds them any more */
static void remove_old_hook_files(const wchar_t *dst)
{
	wchar_t pattern[MAX_PATH];
	wchar_t dir[MAX_PATH];
	wchar_t path[MAX_PATH];
	WIN32_FIND_DATAW wfd;
	HANDLE h;
	const wchar_t *slash;

	if (FAILED(StringCbPrintfW(pattern, sizeof(pattern), L"%s.old-*", dst))) {
		return;
	}
	slash = wcsrchr(dst, L'\\');
	if (!slash || (size_t)(slash - dst + 1) >= MAX_PATH) {
		return;
	}
	wcsncpy_s(dir, MAX_PATH, dst, (size_t)(slash - dst + 1));

	h = FindFirstFileW(pattern, &wfd);
	if (h == INVALID_HANDLE_VALUE) {
		return;
	}
	do {
		if (SUCCEEDED(StringCbPrintfW(path, sizeof(path), L"%s%s", dir, wfd.cFileName))) {
			DeleteFileW(path); /* fails while a program still holds it: next time */
		}
	} while (FindNextFileW(h, &wfd));
	FindClose(h);
}

static LSTATUS get_reg(HKEY hkey, LPCWSTR sub_key, LPCWSTR value_name, bool b64)
{
	HKEY key;
	LSTATUS status;
	DWORD flags = b64 ? KEY_WOW64_64KEY : KEY_WOW64_32KEY;
	DWORD size = sizeof(DWORD);
	DWORD val;

	status = RegOpenKeyEx(hkey, sub_key, 0, KEY_READ | flags, &key);
	if (status == ERROR_SUCCESS) {
		status = RegQueryValueExW(key, value_name, NULL, NULL, (LPBYTE)&val, &size);
		RegCloseKey(key);
	}
	return status;
}

#define get_programdata_path(path, subpath)                                                   \
	do {                                                                                  \
		SHGetFolderPathW(NULL, CSIDL_COMMON_APPDATA, NULL, SHGFP_TYPE_CURRENT, path); \
		StringCbCatW(path, sizeof(path), L"\\");                                      \
		StringCbCatW(path, sizeof(path), subpath);                                    \
	} while (false)

#define make_filename(str, name, ext)                                \
	do {                                                         \
		StringCbCatW(str, sizeof(str), name);                \
		StringCbCatW(str, sizeof(str), b64 ? L"64" : L"32"); \
		StringCbCatW(str, sizeof(str), ext);                 \
	} while (false)

/* ------------------------------------------------------------------------- */
/* function to get the path to the hook                                      */

static bool programdata64_hook_exists = false;
static bool programdata32_hook_exists = false;

/* Frame-locked build: the %ProgramData% copy was found identical to this
 * build's hook (or made so) at startup; its size and write time then, to see
 * a later replacement (a stock OBS started since) without reading the file */
struct hook_stamp {
	bool ours;
	FILETIME written;
	DWORD size_high, size_low;
};
static struct hook_stamp programdata64_stamp = {0};
static struct hook_stamp programdata32_stamp = {0};

static bool hook_stamp_read(const wchar_t *path, struct hook_stamp *stamp)
{
	WIN32_FILE_ATTRIBUTE_DATA fad;

	if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) {
		return false;
	}
	stamp->written = fad.ftLastWriteTime;
	stamp->size_high = fad.nFileSizeHigh;
	stamp->size_low = fad.nFileSizeLow;
	return true;
}

static bool hook_stamp_unchanged(const wchar_t *path, const struct hook_stamp *stamp)
{
	struct hook_stamp now = {0};

	return stamp->ours && hook_stamp_read(path, &now) && CompareFileTime(&now.written, &stamp->written) == 0 &&
	       now.size_high == stamp->size_high && now.size_low == stamp->size_low;
}

char *get_hook_path(bool b64)
{
	wchar_t path[MAX_PATH];

	get_programdata_path(path, L"obs-studio-hook\\");
	make_filename(path, L"graphics-hook", L".dll");

	/* Frame-locked build: inject the %ProgramData% copy only while it is
	 * this build's hook.  That folder carries the permission Microsoft
	 * Store / Game Pass (app container) games need to load a DLL, which a
	 * portable folder does not; but update_hook_file() found it holding
	 * the stock hook (without the present log) on an OBS installed with
	 * the same version, so anything else injects the hook shipped next to
	 * this plugin (core\win-capture\data). */
	if (hook_stamp_unchanged(path, b64 ? &programdata64_stamp : &programdata32_stamp)) {
		char *path_utf8 = NULL;
		os_wcs_to_utf8_ptr(path, 0, &path_utf8);
		if (path_utf8) {
			return path_utf8;
		}
	}

	char *own_hook = obs_module_file(b64 ? "graphics-hook64.dll" : "graphics-hook32.dll");
	if (own_hook)
		return own_hook;

	if ((b64 && programdata64_hook_exists) || (!b64 && programdata32_hook_exists)) {
		char *path_utf8 = NULL;
		os_wcs_to_utf8_ptr(path, 0, &path_utf8);
		return path_utf8;
	}

	return obs_module_file(b64 ? "graphics-hook64.dll" : "graphics-hook32.dll");
}

/* ------------------------------------------------------------------------- */
/* initialization                                                            */

#define IMPLICIT_LAYERS L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers"

#undef warn
#define warn(format, ...) blog(LOG_WARNING, "update_hook_file: " format, ##__VA_ARGS__)

static bool update_hook_file(bool b64, struct hook_stamp *stamp)
{
	wchar_t temp[MAX_PATH];
	wchar_t src[MAX_PATH];
	wchar_t dst[MAX_PATH];
	wchar_t src_json[MAX_PATH];
	wchar_t dst_json[MAX_PATH];

	StringCbCopyW(temp, sizeof(temp), L"..\\..\\core\\win-capture\\data\\");
	make_filename(temp, L"obs-vulkan", L".json");

	if (_wfullpath(src_json, temp, MAX_PATH) == NULL) {
		warn("failed to get full path for %ls", temp);
		return false;
	}

	StringCbCopyW(temp, sizeof(temp), L"..\\..\\core\\win-capture\\data\\");
	make_filename(temp, L"graphics-hook", L".dll");

	if (_wfullpath(src, temp, MAX_PATH) == NULL) {
		warn("failed to get full path for %ls", temp);
		return false;
	}

	get_programdata_path(temp, L"obs-studio-hook\\");
	StringCbCopyW(dst_json, sizeof(dst_json), temp);
	StringCbCopyW(dst, sizeof(dst), temp);
	make_filename(dst_json, L"obs-vulkan", L".json");
	make_filename(dst, L"graphics-hook", L".dll");

	if (!file_exists(src)) {
		warn("source graphics-hook%d.dll missing", b64 ? 64 : 32);
		return false;
	}
	if (!file_exists(src_json)) {
		warn("source obs-vulkan%d.json missing", b64 ? 64 : 32);
		return false;
	}
	remove_old_hook_files(dst);

	if (!file_exists(dst) || !file_exists(dst_json)) {
		if (!CreateDirectoryW(temp, NULL)) {
			DWORD err = GetLastError();
			if (err != ERROR_ALREADY_EXISTS) {
				warn("failed to create directory %ls (%lu)", temp, err);
				return false;
			}
		}
		if (has_elevation())
			add_aap_perms(temp);
		if (!CopyFileW(src_json, dst_json, false)) {
			warn("failed to install %ls (%lu)", dst_json, GetLastError());
			return false;
		}
		/* (the DLL may be there, and held loaded by a running program,
		 * while only the json is missing) */
		if (!copy_over_busy_file(src, dst)) {
			warn("failed to install %ls (%lu)", dst, GetLastError());
			return false;
		}
		stamp->ours = hook_stamp_read(dst, stamp);
		return true;
	}

	if (has_elevation())
		add_aap_perms(temp);

	struct win_version_info ver_src = {0};
	struct win_version_info ver_dst = {0};
	if (!get_dll_ver(src, &ver_src)) {
		warn("failed to get version of source");
		return false;
	}
#ifndef _DEBUG
	if (!get_dll_ver(dst, &ver_dst)) {
		warn("failed to get version of %ls", dst);
		return false;
	}
#endif

	/* if source is greater than dst, overwrite new file  */
	while (win_version_compare(&ver_dst, &ver_src) < 0) {
		if (!CopyFileW(src_json, dst_json, false)) {
			warn("failed to update %ls (%lu)", dst_json, GetLastError());
			return false;
		}
		if (!copy_over_busy_file(src, dst)) {
			warn("failed to update %ls (%lu)", dst, GetLastError());
			return false;
		}

		if (!get_dll_ver(dst, &ver_dst)) {
			warn("failed to get version of %ls", dst);
			return false;
		}
	}

	/* do not use if major version incremented in target compared to
	 * ours */
	if (ver_dst.major > ver_src.major) {
		warn("target %ls has major version %d, source has major version %d", dst, ver_dst.major, ver_src.major);
		return false;
	}

	/* Frame-locked build: the %ProgramData% copy is not only an injection
	 * source.  It is the DLL the Vulkan loader loads into every Vulkan (and
	 * many OpenGL) game at start, through the implicit layer registered in
	 * init_vulkan_registry(), and a game that already carries a hook DLL is
	 * never injected with ours (attempt_existing_hook).  Stock OBS replaces
	 * the copy only when the file version rises, and this build carries the
	 * stock version, so the stock hook (no frame ring, no present log) kept
	 * being loaded.  Keep the copy identical to ours instead. */
	if (!files_identical(src, dst) || !files_identical(src_json, dst_json)) {
		if (!CopyFileW(src_json, dst_json, false) || !copy_over_busy_file(src, dst)) {
			warn("frame-lock: could not update %ls to this build's hook (%lu); a running Vulkan or "
			     "OpenGL program may hold it open: close them and restart OBS, or Vulkan/OpenGL games "
			     "will load the old hook without the present log",
			     dst, GetLastError());
		} else {
			blog(LOG_INFO, "frame-lock: updated %ls to this build's graphics hook", dst);
			stamp->ours = hook_stamp_read(dst, stamp);
		}
	} else {
		blog(LOG_INFO, "frame-lock: %ls is this build's graphics hook", dst);
		stamp->ours = hook_stamp_read(dst, stamp);
	}

	return true;
}

#undef warn
#define warn(format, ...) blog(LOG_WARNING, "[Vulkan Capture Init]: " format, ##__VA_ARGS__)

/* Sets vulkan layer registry if it doesn't already exist */
static void init_vulkan_registry(bool b64)
{
	DWORD flags = b64 ? KEY_WOW64_64KEY : KEY_WOW64_32KEY;
	HKEY key = NULL;
	LSTATUS s;

	wchar_t path[MAX_PATH];
	get_programdata_path(path, L"obs-studio-hook\\");
	make_filename(path, L"obs-vulkan", L".json");

	s = get_reg(HKEY_LOCAL_MACHINE, IMPLICIT_LAYERS, path, b64);

	if (s == ERROR_FILE_NOT_FOUND) {
		s = get_reg(HKEY_CURRENT_USER, IMPLICIT_LAYERS, path, b64);

		if (s != ERROR_FILE_NOT_FOUND && s != ERROR_SUCCESS) {
			warn("Failed to query registry keys: %d", (int)s);
			goto finish;
		}

		if (s == ERROR_SUCCESS && has_elevation()) {
			s = RegOpenKeyEx(HKEY_CURRENT_USER, IMPLICIT_LAYERS, 0, KEY_WRITE | flags, &key);
			if (s == ERROR_SUCCESS) {
				RegDeleteValueW(key, path);
				RegCloseKey(key);
				s = -1;
				key = NULL;
			}
		}
	} else if (s != ERROR_SUCCESS) {
		warn("Failed to query registry keys: %d", (int)s);
		goto finish;
	}

	if (s == ERROR_SUCCESS) {
		goto finish;
	}

	HKEY type = has_elevation() ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
	DWORD temp;

	s = RegCreateKeyExW(type, IMPLICIT_LAYERS, 0, NULL, 0, KEY_WRITE | flags, NULL, &key, &temp);
	if (s != ERROR_SUCCESS) {
		warn("Failed to create registry key");
		goto finish;
	}

	DWORD zero = 0;
	s = RegSetValueExW(key, path, 0, REG_DWORD, (const BYTE *)&zero, sizeof(zero));
	if (s != ERROR_SUCCESS) {
		warn("Failed to set registry value");
	}

finish:
	if (key)
		RegCloseKey(key);
}

void init_hook_files()
{
	if (update_hook_file(true, &programdata64_stamp)) {
		programdata64_hook_exists = true;
		init_vulkan_registry(true);
	}
	if (update_hook_file(false, &programdata32_stamp)) {
		programdata32_hook_exists = true;
		init_vulkan_registry(false);
	}
}
