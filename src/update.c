#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <process.h>
#include <wchar.h>
#include "version.h"
#include "update.h"

#define REPO_PATH L"/clmove1337/boomer-windows"
#define RELEASES_PATH REPO_PATH L"/releases/"
#define RELEASE_TAG_URL L"https://github.com" RELEASES_PATH L"tag/"
#define HELPER_SUFFIX L".updater.exe"
#define UPDATE_LIMIT (16 * 1024 * 1024)
#define STARTUP_TIMEOUT 30000
#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)

static int parse_version(const wchar_t *tag, unsigned part[3]) {
    if (*tag == L'v') tag++;
    for (int i = 0; i < 3; i++) {
        if (*tag < L'0' || *tag > L'9') return 0;
        if (*tag == L'0' && tag[1] >= L'0' && tag[1] <= L'9') return 0;
        part[i] = 0;
        do {
            if (part[i] > 99999) return 0;
            part[i] = part[i] * 10 + (*tag++ - L'0');
        } while (*tag >= L'0' && *tag <= L'9');
        if (i < 2 && *tag++ != L'.') return 0;
    }
    return *tag == L'\0';
}

static int compare_versions(const unsigned left[3], const unsigned right[3]) {
    for (int i = 0; i < 3; i++) {
        if (left[i] < right[i]) return -1;
        if (left[i] > right[i]) return 1;
    }
    return 0;
}

static int release_tag(const wchar_t *location, wchar_t tag[32]) {
    const wchar_t *prefix = RELEASE_TAG_URL;
    const wchar_t *relative = RELEASES_PATH L"tag/";
    if (!wcsncmp(location, prefix, wcslen(prefix))) location += wcslen(prefix);
    else if (!wcsncmp(location, relative, wcslen(relative))) location += wcslen(relative);
    else return 0;
    unsigned version[3];
    return *location == L'v' && parse_version(location, version) && wcscpy_s(tag, 32, location) == 0;
}

static HINTERNET request(HINTERNET connection, const wchar_t *path, DWORD redirect_policy, DWORD *status) {
    HINTERNET req = WinHttpOpenRequest(connection, L"GET", path, NULL, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) return NULL;
    DWORD size = sizeof(*status);
    if (!WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy)) ||
        !WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, NULL) ||
        !WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, status, &size, NULL)) {
        WinHttpCloseHandle(req);
        return NULL;
    }
    return req;
}

static int latest_tag(HINTERNET connection, wchar_t tag[32]) {
    DWORD status = 0;
    HINTERNET req = request(connection, RELEASES_PATH L"latest", WINHTTP_OPTION_REDIRECT_POLICY_NEVER, &status);
    if (!req) return 0;
    wchar_t location[256];
    DWORD size = sizeof(location);
    int ok = (status == 301 || status == 302 || status == 307 || status == 308) &&
             WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, NULL, location, &size, NULL) &&
             release_tag(location, tag);
    WinHttpCloseHandle(req);
    return ok;
}

static BYTE *download(HINTERNET connection, const wchar_t *tag, const wchar_t *name, DWORD limit, DWORD *size) {
    wchar_t path[192];
    swprintf(path, _countof(path), RELEASES_PATH L"download/%ls/%ls", tag, name);
    DWORD status = 0;
    HINTERNET req = request(connection, path, WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP, &status);
    if (!req) return NULL;
    BYTE *data = NULL;
    DWORD total = 0;
    DWORD capacity = 0;
    if (status == 200) {
        BYTE chunk[8192];
        for (;;) {
            DWORD count = 0;
            if (!WinHttpReadData(req, chunk, sizeof(chunk), &count) || count > limit - total) goto failed;
            if (!count) break;
            if (!data || total + count > capacity) {
                DWORD next = min(limit, max(total + count, max(capacity * 2, (DWORD)sizeof(chunk))));
                BYTE *grown = realloc(data, next);
                if (!grown) goto failed;
                data = grown;
                capacity = next;
            }
            memcpy(data + total, chunk, count);
            total += count;
        }
    }
    *size = total;
    WinHttpCloseHandle(req);
    return data;

failed:
    free(data);
    WinHttpCloseHandle(req);
    return NULL;
}

static int hex_digit(BYTE value) {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

static int parse_checksum(const BYTE *text, DWORD size, BYTE digest[32]) {
    while (size && (text[size - 1] == '\n' || text[size - 1] == '\r')) size--;
    if (size != 64) return 0;
    for (DWORD i = 0; i < 32; i++) {
        int hi = hex_digit(text[i * 2]);
        int lo = hex_digit(text[i * 2 + 1]);
        if (hi < 0 || lo < 0) return 0;
        digest[i] = (BYTE)(hi * 16 + lo);
    }
    return 1;
}

static int verify_checksum(BYTE *data, DWORD size, const BYTE *checksum, DWORD checksum_size) {
    BYTE expected[32], actual[32];
    if (!parse_checksum(checksum, checksum_size, expected)) return 0;
    BCRYPT_ALG_HANDLE algorithm;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) return 0;
    int ok = BCryptHash(algorithm, NULL, 0, data, size, actual, sizeof(actual)) == 0 &&
             memcmp(actual, expected, sizeof(actual)) == 0;
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return ok;
}

void update_request(const wchar_t *tag, UpdateReply *reply) {
    *reply = (UpdateReply){0};
    reply->result = tag ? UPDATE_DOWNLOAD_FAILED : UPDATE_FAILED;
    unsigned local[3], remote[3];
    if (!parse_version(BOOMER_VERSION, local)) return;
    HINTERNET session = WinHttpOpen(L"boomer/" BOOMER_VERSION, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return;
    HINTERNET connection = WinHttpSetTimeouts(session, 5000, 5000, 10000, 10000) ?
                           WinHttpConnect(session, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0) : NULL;
    if (connection) {
        if (!tag && latest_tag(connection, reply->tag) && parse_version(reply->tag, remote))
            reply->result = compare_versions(remote, local) > 0 ? UPDATE_AVAILABLE : UPDATE_CURRENT;
        if (tag && *tag == L'v' && parse_version(tag, remote) && compare_versions(remote, local) > 0) {
            DWORD checksum_size = 0, size = 0;
            BYTE *checksum = download(connection, tag, L"boomer.exe.sha256", 128, &checksum_size);
            BYTE *data = checksum ? download(connection, tag, L"boomer.exe", UPDATE_LIMIT, &size) : NULL;
            if (data && size >= 1024 && data[0] == 'M' && data[1] == 'Z' &&
                verify_checksum(data, size, checksum, checksum_size)) {
                reply->result = UPDATE_STAGED;
                reply->data = data;
                reply->size = size;
            } else {
                free(data);
            }
            free(checksum);
        }
        WinHttpCloseHandle(connection);
    }
    WinHttpCloseHandle(session);
}

typedef struct {
    UpdateReply reply;
    HWND window;
    wchar_t tag[32];
} UpdateWork;

static void *volatile pending_reply;

UpdateReply *update_take_reply(void) {
    return InterlockedExchangePointer(&pending_reply, NULL);
}

static unsigned __stdcall update_thread(void *argument) {
    UpdateWork *work = argument;
    int downloading = work->tag[0] != L'\0';
    update_request(downloading ? work->tag : NULL, &work->reply);
    HWND window = work->window;
    InterlockedExchangePointer(&pending_reply, &work->reply);
    if (!PostMessageW(window, WM_UPDATE_RESULT, 0, 0)) {
        UpdateReply *reply = update_take_reply();
        if (reply) {
            free(reply->data);
            free(reply);
        }
    }
    return 0;
}

int update_start(HWND window, const wchar_t *tag) {
    UpdateWork *work = calloc(1, sizeof(*work));
    if (!work) return 0;
    work->window = window;
    if (tag) wcscpy_s(work->tag, _countof(work->tag), tag);
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, update_thread, work, 0, NULL);
    if (!thread) { free(work); return 0; }
    CloseHandle(thread);
    return 1;
}

static int with_suffix(wchar_t out[MAX_PATH], const wchar_t *path, const wchar_t *suffix) {
    return swprintf(out, MAX_PATH, L"%ls%ls", path, suffix) > 0;
}

static int own_path(wchar_t path[MAX_PATH]) {
    DWORD length = GetModuleFileNameW(NULL, path, MAX_PATH);
    return length && length < MAX_PATH;
}

static HANDLE open_update_lock(const wchar_t *path, BOOL inheritable) {
    wchar_t lock_path[MAX_PATH];
    if (!with_suffix(lock_path, path, L".update.lock")) return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES security = {sizeof(security), NULL, inheritable};
    return CreateFileW(lock_path, GENERIC_WRITE, 0, &security, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
}

void update_cleanup(void) {
    wchar_t path[MAX_PATH], helper[MAX_PATH], candidate[MAX_PATH], backup[MAX_PATH];
    if (!own_path(path) || !with_suffix(helper, path, HELPER_SUFFIX) ||
        !with_suffix(candidate, path, L".new") || !with_suffix(backup, path, L".previous")) return;
    if (GetFileAttributesW(helper) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(candidate) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(backup) == INVALID_FILE_ATTRIBUTES) return;
    HANDLE lock = open_update_lock(path, FALSE);
    if (lock == INVALID_HANDLE_VALUE) return;
    // A normal successful launch can finish cleanup after an interrupted update.
    DeleteFileW(helper);
    DeleteFileW(candidate);
    DeleteFileW(backup);
    CloseHandle(lock);
}

static int write_candidate(const wchar_t *path, const UpdateReply *reply) {
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;
    DWORD written = 0;
    int ok = WriteFile(file, reply->data, reply->size, &written, NULL) && written == reply->size &&
             FlushFileBuffers(file);
    CloseHandle(file);
    if (!ok) DeleteFileW(path);
    return ok;
}

static int spawn(const wchar_t *path, wchar_t *command, HANDLE *handles, SIZE_T handle_count, HANDLE *process) {
    STARTUPINFOEXW startup = {0};
    startup.StartupInfo.cb = sizeof(startup);
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    if (!size) return 0;
    startup.lpAttributeList = malloc(size);
    if (!startup.lpAttributeList) return 0;
    int initialized = InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size);
    PROCESS_INFORMATION info;
    int ok = initialized &&
             UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       handles, sizeof(*handles) * handle_count, NULL, NULL) &&
             CreateProcessW(path, command, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                            &startup.StartupInfo, &info);
    if (initialized) DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    if (!ok) return 0;
    CloseHandle(info.hThread);
    *process = info.hProcess;
    return 1;
}

int update_launch(const UpdateReply *reply, const wchar_t *arguments) {
    wchar_t path[MAX_PATH], candidate[MAX_PATH], helper[MAX_PATH];
    if (!own_path(path) || !with_suffix(candidate, path, L".new") ||
        !with_suffix(helper, path, HELPER_SUFFIX)) return 0;
    HANDLE lock = open_update_lock(path, TRUE);
    if (lock == INVALID_HANDLE_VALUE) return 0;
    HANDLE current = GetCurrentProcess(), parent = NULL, child = NULL;
    DeleteFileW(candidate);
    DeleteFileW(helper);
    int ok = write_candidate(candidate, reply) && CopyFileW(path, helper, TRUE) &&
             DuplicateHandle(current, current, current, &parent, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                             TRUE, 0);
    if (ok) {
        wchar_t command[MAX_PATH + 320];
        swprintf(command, _countof(command), L"\"%ls\" --apply-update %llu %llu \"%ls\"",
                 helper, (unsigned long long)(UINT_PTR)parent, (unsigned long long)(UINT_PTR)lock, arguments);
        HANDLE handles[] = {parent, lock};
        ok = spawn(helper, command, handles, _countof(handles), &child);
    }
    if (child) CloseHandle(child);
    if (parent) CloseHandle(parent);
    if (!ok) { DeleteFileW(candidate); DeleteFileW(helper); }
    CloseHandle(lock);
    return ok;
}

HANDLE update_ready_handle(const wchar_t *value) {
    wchar_t *end;
    if (*value < L'0' || *value > L'9') return NULL;
    unsigned long long number = wcstoull(value, &end, 10);
    if (*end || !number || number >= (unsigned long long)UINTPTR_MAX) return NULL;
    return (HANDLE)(UINT_PTR)number;
}

static int launch_plain(const wchar_t *path, const wchar_t *arguments) {
    wchar_t command[MAX_PATH + 256];
    swprintf(command, _countof(command), L"\"%ls\" %ls", path, arguments);
    STARTUPINFOW startup = {sizeof(startup)};
    PROCESS_INFORMATION info;
    if (!CreateProcessW(path, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &info)) return 0;
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
    return 1;
}

static int start_updated(const wchar_t *path, const wchar_t *arguments, HANDLE ready) {
    wchar_t command[MAX_PATH + 320];
    swprintf(command, _countof(command), L"\"%ls\" %ls --update-ready=%llu", path, arguments,
             (unsigned long long)(UINT_PTR)ready);
    HANDLE process = NULL;
    if (!spawn(path, command, &ready, 1, &process)) return 0;
    HANDLE handles[] = {ready, process};
    DWORD result = WaitForMultipleObjects(_countof(handles), handles, FALSE, STARTUP_TIMEOUT);
    int ok = result == WAIT_OBJECT_0 && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    if (!ok && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
        TerminateProcess(process, 1);
        WaitForSingleObject(process, 5000);
    }
    CloseHandle(process);
    return ok;
}

int update_apply(const wchar_t *parent_handle, const wchar_t *lock_handle, const wchar_t *arguments) {
    HANDLE parent = update_ready_handle(parent_handle);
    HANDLE lock = update_ready_handle(lock_handle);
    wchar_t path[MAX_PATH], candidate[MAX_PATH], backup[MAX_PATH];
    DWORD parent_id = parent ? GetProcessId(parent) : 0;
    if (!parent_id || parent_id == GetCurrentProcessId() || !lock ||
        GetFileType(lock) != FILE_TYPE_DISK || !own_path(path) || wcslen(arguments) >= 128) return 1;
    // The target is the executable this helper was copied from.
    size_t length = wcslen(path), suffix_length = wcslen(HELPER_SUFFIX);
    if (length <= suffix_length || wcscmp(path + length - suffix_length, HELPER_SUFFIX)) return 1;
    path[length - suffix_length] = L'\0';
    if (!with_suffix(candidate, path, L".new") || !with_suffix(backup, path, L".previous")) return 1;

    SECURITY_ATTRIBUTES security = {sizeof(security), NULL, TRUE};
    HANDLE ready = CreateEventW(&security, TRUE, FALSE, NULL);
    if (WaitForSingleObject(parent, STARTUP_TIMEOUT) != WAIT_OBJECT_0) {
        DeleteFileW(candidate);
        if (ready) CloseHandle(ready);
        MessageBoxW(NULL, L"Boomer did not exit in time. The update was cancelled.", L"boomer", MB_ICONERROR);
        return 1;
    }
    CloseHandle(parent);
    // A previous backup can remain if an earlier rollback couldn't replace the executable.
    // Keep it until the user can recover it.
    int backed_up = ready && CopyFileW(path, backup, TRUE);
    int installed = backed_up && MoveFileExW(candidate, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    int ok = installed && start_updated(path, arguments, ready);
    if (ok) {
        DeleteFileW(backup);
    } else {
        int restored = !installed || MoveFileExW(backup, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (!installed && backed_up) DeleteFileW(backup);
        if (restored) {
            int relaunched = launch_plain(path, arguments);
            MessageBoxW(NULL, relaunched ?
                        L"The update failed. The previous version was restarted." :
                        L"The update failed. The previous executable is available to start manually.",
                        L"boomer", MB_ICONERROR);
        } else {
            MessageBoxW(NULL, L"The update failed. The previous executable is saved as boomer.exe.previous next to Boomer.",
                        L"boomer", MB_ICONERROR);
        }
    }
    if (ready) CloseHandle(ready);
    DeleteFileW(candidate);
    CloseHandle(lock);
    return ok ? 0 : 1;
}

int update_self_test(void) {
    wchar_t tag[32];
    unsigned left[3], right[3];
    CHECK(release_tag(RELEASE_TAG_URL L"v2.2.1", tag) && !wcscmp(tag, L"v2.2.1"));
    CHECK(release_tag(RELEASES_PATH L"tag/v2.2.1", tag));
    CHECK(!release_tag(L"https://example.org" RELEASES_PATH L"tag/v2.2.1", tag));
    CHECK(!release_tag(RELEASE_TAG_URL L"v2.2.1-beta", tag));
    CHECK(!release_tag(RELEASE_TAG_URL L"v2.2.1/extra", tag));
    CHECK(!release_tag(RELEASE_TAG_URL L"v2.02.1", tag));
    CHECK(parse_version(L"v2.10.0", left) && parse_version(L"2.9.9", right));
    CHECK(compare_versions(left, right) > 0 && compare_versions(right, left) < 0 &&
          compare_versions(left, left) == 0);
    BYTE payload[] = "abc";
    const BYTE checksum[] = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\r\n";
    CHECK(verify_checksum(payload, 3, checksum, sizeof(checksum) - 1));
    CHECK(!verify_checksum(payload, 2, checksum, sizeof(checksum) - 1));
    CHECK(!verify_checksum(payload, 3, checksum, 63));
    return 0;
}
