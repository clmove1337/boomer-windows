#ifndef BOOMER_UPDATE_H
#define BOOMER_UPDATE_H

#define WM_UPDATE_RESULT (WM_APP + 2)

enum UpdateResult {
    UPDATE_FAILED,
    UPDATE_DOWNLOAD_FAILED,
    UPDATE_CURRENT,
    UPDATE_AVAILABLE,
    UPDATE_STAGED
};

typedef struct {
    enum UpdateResult result;
    wchar_t tag[32];
    BYTE *data;
    DWORD size;
} UpdateReply;

void update_request(const wchar_t *tag, UpdateReply *reply);
int update_start(HWND window, const wchar_t *tag);
UpdateReply *update_take_reply(void);
int update_launch(const UpdateReply *reply, const wchar_t *arguments);
void update_cleanup(void);
int update_apply(const wchar_t *parent_handle, const wchar_t *lock_handle, const wchar_t *arguments);
HANDLE update_ready_handle(const wchar_t *value);
int update_self_test(void);

#endif
