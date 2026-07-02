#include <pspkernel.h>
#include <pspdebug.h>
#include <pspiofilemgr.h>
#include <pspnet_inet.h>
#include <wolfssh/ssh.h>
#include <wolfssh/error.h>
#include <wolfssl/wolfcrypt/types.h>

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "config.h"
#include "ssh_server.h"
#include "ui.h"

#define printf ui_logf

static int g_client_total = 0;

typedef struct AuthConfig {
    const char* username;
    const char* password;
} AuthConfig;

typedef struct ChannelReqContext {
    int shell_has_pty;
} ChannelReqContext;

typedef struct ShellState {
    char cwd[PSP_SSH_MAX_PATH];
} ShellState;

static int psp_net_error_to_wolfssh(const char* op, int fd)
{
    int err = sceNetInetGetErrno();

    printf("%s fd=%d failed: 0x%08X\n", op, fd, (unsigned int)err);

    if (err == EAGAIN || err == EWOULDBLOCK) {
        return WS_CBIO_ERR_WANT_READ;
    }
    if (err == ECONNRESET) {
        return WS_CBIO_ERR_CONN_RST;
    }
    if (err == EINTR) {
        return WS_CBIO_ERR_ISR;
    }
    if (err == ECONNABORTED || err == EPIPE) {
        return WS_CBIO_ERR_CONN_CLOSE;
    }

    return WS_CBIO_ERR_GENERAL;
}

static int ssh_recv_cb(WOLFSSH* ssh, void* buf, word32 sz, void* ctx)
{
    int fd = (int)(intptr_t)ctx;
    ssize_t rc;

    (void)ssh;
    rc = sceNetInetRecv(fd, buf, sz, 0);
    if (rc == 0) {
        printf("recv fd=%d closed\n", fd);
        return WS_CBIO_ERR_CONN_CLOSE;
    }
    if (rc < 0) {
        return psp_net_error_to_wolfssh("recv", fd);
    }

    return (int)rc;
}

static int ssh_send_cb(WOLFSSH* ssh, void* buf, word32 sz, void* ctx)
{
    int fd = (int)(intptr_t)ctx;
    ssize_t rc;

    (void)ssh;
    rc = sceNetInetSend(fd, buf, sz, 0);
    if (rc == 0) {
        printf("send fd=%d closed\n", fd);
        return WS_CBIO_ERR_CONN_CLOSE;
    }
    if (rc < 0) {
        return psp_net_error_to_wolfssh("send", fd);
    }

    return (int)rc;
}

static int fixed_time_equal(const byte* data, word32 data_sz, const char* text)
{
    word32 i;
    word32 text_sz = (word32)strlen(text);
    byte diff = (byte)(data_sz ^ text_sz);

    for (i = 0; i < data_sz || i < text_sz; ++i) {
        byte a = i < data_sz ? data[i] : 0;
        byte b = i < text_sz ? (byte)text[i] : 0;
        diff |= (byte)(a ^ b);
    }

    return diff == 0;
}

static int user_auth_cb(byte auth_type, WS_UserAuthData* auth_data, void* ctx)
{
    const AuthConfig* auth = (const AuthConfig*)ctx;

    printf("auth request type=0x%02X\n", auth_type);

    if (auth_type != WOLFSSH_USERAUTH_PASSWORD) {
        printf("auth rejected: unsupported type\n");
        return WOLFSSH_USERAUTH_INVALID_AUTHTYPE;
    }

    if (auth_data == NULL || auth == NULL ||
        !fixed_time_equal(auth_data->username, auth_data->usernameSz,
                          auth->username)) {
        printf("auth rejected: invalid user\n");
        return WOLFSSH_USERAUTH_INVALID_USER;
    }

    if (!fixed_time_equal(auth_data->sf.password.password,
                          auth_data->sf.password.passwordSz,
                          auth->password)) {
        printf("auth rejected: invalid password\n");
        return WOLFSSH_USERAUTH_INVALID_PASSWORD;
    }

    printf("auth accepted\n");
    return WOLFSSH_USERAUTH_SUCCESS;
}

static int channel_req_shell_cb(WOLFSSH_CHANNEL* channel, void* ctx)
{
    ChannelReqContext* req = (ChannelReqContext*)ctx;

    if (req != NULL) {
#ifdef WOLFSSH_TERM
        req->shell_has_pty = wolfSSH_ChannelIsPty(channel) > 0;
#else
        (void)channel;
        req->shell_has_pty = 0;
#endif
    }
    else {
        (void)channel;
    }

    printf("shell request accepted pty=%d\n",
           req != NULL ? req->shell_has_pty : 0);
    return WS_SUCCESS;
}

static int channel_req_ok_cb(WOLFSSH_CHANNEL* channel, void* ctx)
{
    (void)channel;
    (void)ctx;
    printf("channel request accepted\n");
    return WS_SUCCESS;
}

static int send_all(WOLFSSH* ssh, const void* data, int len)
{
    const byte* p = (const byte*)data;

    while (len > 0) {
        int rc = wolfSSH_stream_send(ssh, (byte*)p, (word32)len);
        if (rc <= 0) {
            return -1;
        }
        p += rc;
        len -= rc;
    }

    return 0;
}

static int send_text(WOLFSSH* ssh, const char* text)
{
    return send_all(ssh, text, (int)strlen(text));
}

static int send_format(WOLFSSH* ssh, const char* fmt, ...)
{
    char buf[256];
    va_list args;
    int len;

    va_start(args, fmt);
    len = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    if (len < 0) {
        return -1;
    }
    if (len >= (int)sizeof(buf)) {
        len = (int)sizeof(buf) - 1;
    }

    return send_all(ssh, buf, len);
}

static int load_file(const char* path, byte** out, word32* out_sz)
{
    FILE* f;
    long sz;
    byte* buf;

    *out = NULL;
    *out_sz = 0;

    f = fopen(path, "rb");
    if (f == NULL) {
        return -1;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }

    sz = ftell(f);
    if (sz <= 0 || sz > 64 * 1024) {
        fclose(f);
        return -1;
    }

    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }

    buf = (byte*)malloc((size_t)sz);
    if (buf == NULL) {
        fclose(f);
        return -1;
    }

    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return -1;
    }

    fclose(f);
    *out = buf;
    *out_sz = (word32)sz;
    return 0;
}

static char* next_token(char** cursor)
{
    char* s = *cursor;
    char* start;

    while (*s != '\0' && isspace((unsigned char)*s)) {
        ++s;
    }

    if (*s == '\0') {
        *cursor = s;
        return NULL;
    }

    start = s;
    while (*s != '\0' && !isspace((unsigned char)*s)) {
        ++s;
    }

    if (*s != '\0') {
        *s++ = '\0';
    }

    *cursor = s;
    return start;
}

static int has_device_prefix(const char* path)
{
    const char* colon;
    const char* slash;

    if (path == NULL) {
        return 0;
    }

    colon = strchr(path, ':');
    slash = strchr(path, '/');
    return colon != NULL && (slash == NULL || colon < slash);
}

static int append_component(char* out, size_t out_sz, const char* start,
                            size_t len)
{
    size_t used = strlen(out);

    if (len == 0) {
        return 0;
    }

    if (used > 0 && out[used - 1] != '/') {
        if (used + 1 >= out_sz) {
            return -1;
        }
        out[used++] = '/';
        out[used] = '\0';
    }

    if (used + len >= out_sz) {
        return -1;
    }

    memcpy(out + used, start, len);
    out[used + len] = '\0';
    return 0;
}

static void pop_component(char* out)
{
    char* slash;
    char* root;

    root = strstr(out, ":/");
    if (root == NULL) {
        root = out;
    }
    else {
        root += 2;
    }

    slash = strrchr(out, '/');
    if (slash == NULL || slash < root) {
        return;
    }
    if (slash == root) {
        slash[1] = '\0';
    }
    else {
        *slash = '\0';
    }
}

static int normalize_path(const char* raw, char* out, size_t out_sz)
{
    const char* colon;
    const char* p;

    if (raw == NULL || out == NULL || out_sz == 0) {
        return -1;
    }

    out[0] = '\0';
    colon = strchr(raw, ':');
    if (colon != NULL) {
        size_t dev_len = (size_t)(colon - raw + 1);

        if (dev_len + 2 > out_sz) {
            return -1;
        }
        memcpy(out, raw, dev_len);
        out[dev_len] = '/';
        out[dev_len + 1] = '\0';
        p = colon + 1;
    }
    else {
        if (out_sz < 2) {
            return -1;
        }
        strcpy(out, "/");
        p = raw;
    }

    while (*p == '/') {
        ++p;
    }

    while (*p != '\0') {
        const char* start = p;
        size_t len;

        while (*p != '\0' && *p != '/') {
            ++p;
        }

        len = (size_t)(p - start);
        if (len == 1 && start[0] == '.') {
            /* Skip. */
        }
        else if (len == 2 && start[0] == '.' && start[1] == '.') {
            pop_component(out);
        }
        else if (append_component(out, out_sz, start, len) != 0) {
            return -1;
        }

        while (*p == '/') {
            ++p;
        }
    }

    return 0;
}

static int resolve_path(const ShellState* state, const char* path,
                        char* out, size_t out_sz)
{
    char raw[PSP_SSH_MAX_PATH * 2];

    if (out == NULL || out_sz == 0) {
        return -1;
    }

    if (path == NULL || path[0] == '\0') {
        return normalize_path(state != NULL ? state->cwd : "ms0:/",
                              out, out_sz);
    }

    if (has_device_prefix(path)) {
        return normalize_path(path, out, out_sz);
    }

    if (path[0] == '/') {
        const char* cwd = state != NULL ? state->cwd : "ms0:/";
        const char* colon = strchr(cwd, ':');
        size_t dev_len = colon != NULL ? (size_t)(colon - cwd + 1) : 4;

        if (dev_len + strlen(path) + 1 > sizeof(raw)) {
            return -1;
        }
        memcpy(raw, colon != NULL ? cwd : "ms0:", dev_len);
        strcpy(raw + dev_len, path);
    }
    else {
        const char* cwd = state != NULL ? state->cwd : "ms0:/";
        size_t cwd_len = strlen(cwd);

        if (cwd_len + 1 + strlen(path) + 1 > sizeof(raw)) {
            return -1;
        }
        strcpy(raw, cwd);
        if (cwd_len > 0 && raw[cwd_len - 1] != '/') {
            raw[cwd_len++] = '/';
            raw[cwd_len] = '\0';
        }
        strcpy(raw + cwd_len, path);
    }

    return normalize_path(raw, out, out_sz);
}

static int path_is_dir(const char* path)
{
    SceIoStat stat;

    memset(&stat, 0, sizeof(stat));
    if (sceIoGetstat(path, &stat) < 0) {
        return 0;
    }

    return FIO_SO_ISDIR(stat.st_attr) || FIO_S_ISDIR(stat.st_mode);
}

static const char* base_name(const char* path)
{
    const char* slash;
    const char* colon;

    if (path == NULL || path[0] == '\0') {
        return "";
    }

    slash = strrchr(path, '/');
    colon = strrchr(path, ':');
    if (slash != NULL && (colon == NULL || slash > colon)) {
        return slash + 1;
    }
    if (colon != NULL) {
        return colon + 1;
    }
    return path;
}

static int send_prompt(WOLFSSH* ssh, const ShellState* state)
{
    return send_format(ssh, "%s> ", state != NULL ? state->cwd : "psp");
}

typedef struct CommandHistory {
    char entries[PSP_SSH_HISTORY_SIZE][PSP_SSH_MAX_LINE];
    int count;
    int next;
    int browse;
} CommandHistory;

static void history_init(CommandHistory* history)
{
    memset(history, 0, sizeof(*history));
    history->browse = -1;
}

static void history_reset_browse(CommandHistory* history)
{
    history->browse = -1;
}

static void history_add(CommandHistory* history, const char* line)
{
    int last;
    size_t len;

    if (history == NULL || line == NULL || line[0] == '\0') {
        return;
    }

    if (history->count > 0) {
        last = history->next - 1;
        if (last < 0) {
            last = PSP_SSH_HISTORY_SIZE - 1;
        }
        if (strcmp(history->entries[last], line) == 0) {
            history_reset_browse(history);
            return;
        }
    }

    len = strlen(line);
    if (len >= PSP_SSH_MAX_LINE) {
        len = PSP_SSH_MAX_LINE - 1;
    }
    memcpy(history->entries[history->next], line, len);
    history->entries[history->next][len] = '\0';
    history->next = (history->next + 1) % PSP_SSH_HISTORY_SIZE;
    if (history->count < PSP_SSH_HISTORY_SIZE) {
        history->count++;
    }
    history_reset_browse(history);
}

static const char* history_prev(CommandHistory* history)
{
    if (history == NULL || history->count == 0) {
        return NULL;
    }

    if (history->browse < 0) {
        history->browse = history->count - 1;
    }
    else if (history->browse > 0) {
        history->browse--;
    }

    return history->entries[(history->next - history->count +
                             history->browse + PSP_SSH_HISTORY_SIZE) %
                            PSP_SSH_HISTORY_SIZE];
}

static const char* history_next(CommandHistory* history)
{
    if (history == NULL || history->count == 0 || history->browse < 0) {
        return NULL;
    }

    if (history->browse < history->count - 1) {
        history->browse++;
        return history->entries[(history->next - history->count +
                                 history->browse + PSP_SSH_HISTORY_SIZE) %
                                PSP_SSH_HISTORY_SIZE];
    }

    history->browse = -1;
    return "";
}

static int redraw_line(WOLFSSH* ssh, const ShellState* state, const char* line)
{
    return send_text(ssh, "\r\033[2K") != 0 ||
           send_prompt(ssh, state) != 0 ||
           send_text(ssh, line != NULL ? line : "") != 0;
}

static int command_help(WOLFSSH* ssh)
{
    return send_text(ssh,
        "Commands:\r\n"
        "  help             show this help\r\n"
        "  info             show PSP/network information\r\n"
        "  pwd              show current directory\r\n"
        "  cd [path]        change directory, default ms0:/\r\n"
        "  ls [path]        list a directory\r\n"
        "  cat <path>       print a file\r\n"
        "  hexdump <path>   print file bytes as hex\r\n"
        "  cp <src> <dst>   copy a file\r\n"
        "  mv <src> <dst>   rename or move a file\r\n"
        "  rm <path>        remove a file\r\n"
        "  mkdir <path>     create a directory\r\n"
        "  rmdir <path>     remove an empty directory\r\n"
        "  df [path]        show filesystem usage\r\n"
        "  exit             close the SSH session\r\n");
}

static int command_info(WOLFSSH* ssh, const PspSshServerConfig* config)
{
    unsigned int fw = sceKernelDevkitVersion();

    return send_format(ssh,
        "Title: PSP SSH Server\r\n"
        "Firmware devkit version: 0x%08X\r\n"
        "IP address: %s\r\n"
        "Port: %d\r\n",
        fw,
        config->ip_address != NULL ? config->ip_address : "unknown",
        config->port);
}

static int command_pwd(WOLFSSH* ssh, const ShellState* state)
{
    return send_format(ssh, "%s\r\n", state->cwd);
}

static int command_cd(WOLFSSH* ssh, ShellState* state, const char* path)
{
    SceUID dir;
    char actual_path[PSP_SSH_MAX_PATH];

    if (resolve_path(state, (path != NULL && path[0] != '\0') ? path : "ms0:/",
                     actual_path, sizeof(actual_path)) != 0) {
        return send_text(ssh, "cd: path too long\r\n");
    }

    dir = sceIoDopen(actual_path);
    if (dir < 0) {
        return send_format(ssh, "cd: cannot open %s: 0x%08X\r\n",
                           actual_path, (unsigned int)dir);
    }

    sceIoDclose(dir);
    strncpy(state->cwd, actual_path, sizeof(state->cwd) - 1);
    state->cwd[sizeof(state->cwd) - 1] = '\0';
    return 0;
}

static int command_ls(WOLFSSH* ssh, const ShellState* state, const char* path)
{
    SceUID dir;
    SceIoDirent ent;
    char actual_path[PSP_SSH_MAX_PATH];

    if (resolve_path(state, path, actual_path, sizeof(actual_path)) != 0) {
        return send_text(ssh, "ls: path too long\r\n");
    }

    dir = sceIoDopen(actual_path);
    if (dir < 0) {
        return send_format(ssh, "ls: cannot open %s: 0x%08X\r\n",
                           actual_path, (unsigned int)dir);
    }

    while (1) {
        int rc;

        memset(&ent, 0, sizeof(ent));
        rc = sceIoDread(dir, &ent);
        if (rc <= 0) {
            break;
        }

        if (send_format(ssh, "%c %10u  %s\r\n",
                        FIO_SO_ISDIR(ent.d_stat.st_attr) ? 'd' : '-',
                        (unsigned int)ent.d_stat.st_size,
                        ent.d_name) != 0) {
            sceIoDclose(dir);
            return -1;
        }
    }

    sceIoDclose(dir);
    return 0;
}

static int command_cat(WOLFSSH* ssh, const ShellState* state, const char* path)
{
    FILE* f;
    byte buf[512];
    char actual_path[PSP_SSH_MAX_PATH];

    if (path == NULL || path[0] == '\0') {
        return send_text(ssh, "cat: path required\r\n");
    }

    if (resolve_path(state, path, actual_path, sizeof(actual_path)) != 0) {
        return send_text(ssh, "cat: path too long\r\n");
    }

    f = fopen(actual_path, "rb");
    if (f == NULL) {
        return send_format(ssh, "cat: cannot open %s\r\n", actual_path);
    }

    while (1) {
        size_t n = fread(buf, 1, sizeof(buf), f);
        if (n > 0 && send_all(ssh, buf, (int)n) != 0) {
            fclose(f);
            return -1;
        }
        if (n < sizeof(buf)) {
            break;
        }
    }

    fclose(f);
    return send_text(ssh, "\r\n");
}

static int command_hexdump(WOLFSSH* ssh, const ShellState* state,
                           const char* path)
{
    FILE* f;
    byte buf[16];
    unsigned int offset = 0;
    char actual_path[PSP_SSH_MAX_PATH];

    if (path == NULL || path[0] == '\0') {
        return send_text(ssh, "hexdump: path required\r\n");
    }

    if (resolve_path(state, path, actual_path, sizeof(actual_path)) != 0) {
        return send_text(ssh, "hexdump: path too long\r\n");
    }

    f = fopen(actual_path, "rb");
    if (f == NULL) {
        return send_format(ssh, "hexdump: cannot open %s\r\n", actual_path);
    }

    while (1) {
        size_t i;
        size_t n = fread(buf, 1, sizeof(buf), f);

        if (n == 0) {
            break;
        }

        if (send_format(ssh, "%08X  ", offset) != 0) {
            fclose(f);
            return -1;
        }
        for (i = 0; i < sizeof(buf); ++i) {
            if (i < n) {
                if (send_format(ssh, "%02X ", buf[i]) != 0) {
                    fclose(f);
                    return -1;
                }
            }
            else if (send_text(ssh, "   ") != 0) {
                fclose(f);
                return -1;
            }
        }
        if (send_text(ssh, " |") != 0) {
            fclose(f);
            return -1;
        }
        for (i = 0; i < n; ++i) {
            char ch = isprint(buf[i]) ? (char)buf[i] : '.';
            if (send_all(ssh, &ch, 1) != 0) {
                fclose(f);
                return -1;
            }
        }
        if (send_text(ssh, "|\r\n") != 0) {
            fclose(f);
            return -1;
        }

        offset += (unsigned int)n;
        if (n < sizeof(buf)) {
            break;
        }
    }

    fclose(f);
    return 0;
}

static int command_rm(WOLFSSH* ssh, const ShellState* state, const char* path)
{
    char actual_path[PSP_SSH_MAX_PATH];
    int rc;

    if (path == NULL || path[0] == '\0') {
        return send_text(ssh, "rm: path required\r\n");
    }
    if (resolve_path(state, path, actual_path, sizeof(actual_path)) != 0) {
        return send_text(ssh, "rm: path too long\r\n");
    }

    rc = sceIoRemove(actual_path);
    if (rc < 0) {
        return send_format(ssh, "rm: cannot remove %s: 0x%08X\r\n",
                           actual_path, (unsigned int)rc);
    }
    return 0;
}

static int command_mkdir(WOLFSSH* ssh, const ShellState* state,
                         const char* path)
{
    char actual_path[PSP_SSH_MAX_PATH];
    int rc;

    if (path == NULL || path[0] == '\0') {
        return send_text(ssh, "mkdir: path required\r\n");
    }
    if (resolve_path(state, path, actual_path, sizeof(actual_path)) != 0) {
        return send_text(ssh, "mkdir: path too long\r\n");
    }

    rc = sceIoMkdir(actual_path, 0777);
    if (rc < 0) {
        return send_format(ssh, "mkdir: cannot create %s: 0x%08X\r\n",
                           actual_path, (unsigned int)rc);
    }
    return 0;
}

static int command_rmdir(WOLFSSH* ssh, const ShellState* state,
                         const char* path)
{
    char actual_path[PSP_SSH_MAX_PATH];
    int rc;

    if (path == NULL || path[0] == '\0') {
        return send_text(ssh, "rmdir: path required\r\n");
    }
    if (resolve_path(state, path, actual_path, sizeof(actual_path)) != 0) {
        return send_text(ssh, "rmdir: path too long\r\n");
    }

    rc = sceIoRmdir(actual_path);
    if (rc < 0) {
        return send_format(ssh, "rmdir: cannot remove %s: 0x%08X\r\n",
                           actual_path, (unsigned int)rc);
    }
    return 0;
}

static int command_mv(WOLFSSH* ssh, const ShellState* state, const char* src,
                      const char* dst)
{
    char actual_src[PSP_SSH_MAX_PATH];
    char actual_dst[PSP_SSH_MAX_PATH];
    int rc;

    if (src == NULL || dst == NULL) {
        return send_text(ssh, "mv: source and destination required\r\n");
    }
    if (resolve_path(state, src, actual_src, sizeof(actual_src)) != 0 ||
        resolve_path(state, dst, actual_dst, sizeof(actual_dst)) != 0) {
        return send_text(ssh, "mv: path too long\r\n");
    }

    if (path_is_dir(actual_dst)) {
        size_t len = strlen(actual_dst);
        const char* name = base_name(actual_src);

        if (len + 1 + strlen(name) + 1 > sizeof(actual_dst)) {
            return send_text(ssh, "mv: destination path too long\r\n");
        }
        if (len > 0 && actual_dst[len - 1] != '/') {
            actual_dst[len++] = '/';
            actual_dst[len] = '\0';
        }
        strcpy(actual_dst + len, name);
    }

    rc = sceIoRename(actual_src, actual_dst);
    if (rc < 0) {
        return send_format(ssh, "mv: cannot rename %s to %s: 0x%08X\r\n",
                           actual_src, actual_dst, (unsigned int)rc);
    }
    return 0;
}

static int command_cp(WOLFSSH* ssh, const ShellState* state, const char* src,
                      const char* dst)
{
    FILE* in;
    FILE* out;
    byte buf[2048];
    char actual_src[PSP_SSH_MAX_PATH];
    char actual_dst[PSP_SSH_MAX_PATH];

    if (src == NULL || dst == NULL) {
        return send_text(ssh, "cp: source and destination required\r\n");
    }
    if (resolve_path(state, src, actual_src, sizeof(actual_src)) != 0 ||
        resolve_path(state, dst, actual_dst, sizeof(actual_dst)) != 0) {
        return send_text(ssh, "cp: path too long\r\n");
    }

    if (path_is_dir(actual_dst)) {
        size_t len = strlen(actual_dst);
        const char* name = base_name(actual_src);

        if (len + 1 + strlen(name) + 1 > sizeof(actual_dst)) {
            return send_text(ssh, "cp: destination path too long\r\n");
        }
        if (len > 0 && actual_dst[len - 1] != '/') {
            actual_dst[len++] = '/';
            actual_dst[len] = '\0';
        }
        strcpy(actual_dst + len, name);
    }

    in = fopen(actual_src, "rb");
    if (in == NULL) {
        return send_format(ssh, "cp: cannot open %s\r\n", actual_src);
    }

    out = fopen(actual_dst, "wb");
    if (out == NULL) {
        fclose(in);
        return send_format(ssh, "cp: cannot create %s\r\n", actual_dst);
    }

    while (1) {
        size_t n = fread(buf, 1, sizeof(buf), in);

        if (n > 0 && fwrite(buf, 1, n, out) != n) {
            fclose(out);
            fclose(in);
            return send_format(ssh, "cp: write failed for %s\r\n", actual_dst);
        }
        if (n < sizeof(buf)) {
            break;
        }
    }

    fclose(out);
    fclose(in);
    return 0;
}

static int command_df(WOLFSSH* ssh, const ShellState* state, const char* path)
{
    struct statvfs fs;
    char actual_path[PSP_SSH_MAX_PATH];
    unsigned long long total;
    unsigned long long free_bytes;

    if (resolve_path(state, path, actual_path, sizeof(actual_path)) != 0) {
        return send_text(ssh, "df: path too long\r\n");
    }

    memset(&fs, 0, sizeof(fs));
    if (statvfs(actual_path, &fs) != 0) {
        return send_format(ssh, "df: statvfs failed for %s\r\n", actual_path);
    }

    total = (unsigned long long)fs.f_frsize * (unsigned long long)fs.f_blocks;
    free_bytes = (unsigned long long)fs.f_frsize *
                 (unsigned long long)fs.f_bfree;

    return send_format(ssh,
        "Path: %s\r\n"
        "Block size: %lu\r\n"
        "Total: %llu bytes\r\n"
        "Free: %llu bytes\r\n",
        actual_path, fs.f_frsize, total, free_bytes);
}

static int run_command(WOLFSSH* ssh, const PspSshServerConfig* config,
                       ShellState* state, char* line, int* keep_running)
{
    char* cursor = line;
    char* cmd = next_token(&cursor);
    char* arg = next_token(&cursor);
    char* arg2 = next_token(&cursor);

    if (cmd == NULL) {
        return 0;
    }

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
        return command_help(ssh);
    }
    if (strcmp(cmd, "info") == 0) {
        return command_info(ssh, config);
    }
    if (strcmp(cmd, "pwd") == 0) {
        return command_pwd(ssh, state);
    }
    if (strcmp(cmd, "cd") == 0) {
        return command_cd(ssh, state, arg);
    }
    if (strcmp(cmd, "ls") == 0) {
        return command_ls(ssh, state, arg);
    }
    if (strcmp(cmd, "cat") == 0) {
        return command_cat(ssh, state, arg);
    }
    if (strcmp(cmd, "hexdump") == 0 || strcmp(cmd, "xxd") == 0) {
        return command_hexdump(ssh, state, arg);
    }
    if (strcmp(cmd, "cp") == 0) {
        return command_cp(ssh, state, arg, arg2);
    }
    if (strcmp(cmd, "mv") == 0) {
        return command_mv(ssh, state, arg, arg2);
    }
    if (strcmp(cmd, "rm") == 0) {
        return command_rm(ssh, state, arg);
    }
    if (strcmp(cmd, "mkdir") == 0) {
        return command_mkdir(ssh, state, arg);
    }
    if (strcmp(cmd, "rmdir") == 0) {
        return command_rmdir(ssh, state, arg);
    }
    if (strcmp(cmd, "df") == 0) {
        return command_df(ssh, state, arg);
    }
    if (strcmp(cmd, "exit") == 0 || strcmp(cmd, "quit") == 0) {
        *keep_running = 0;
        return send_text(ssh, "bye\r\n");
    }

    return send_format(ssh, "%s: unknown command\r\n", cmd);
}

static int interactive_shell(WOLFSSH* ssh, const PspSshServerConfig* config,
                             int echo_input)
{
    ShellState state;
    CommandHistory history;
    char line[PSP_SSH_MAX_LINE];
    int line_len = 0;
    int recalled_cooked_line = 0;
    int keep_running = 1;

    strncpy(state.cwd, "ms0:/", sizeof(state.cwd) - 1);
    state.cwd[sizeof(state.cwd) - 1] = '\0';
    history_init(&history);
    memset(line, 0, sizeof(line));

    if (send_text(ssh,
        "\r\nPSP SSH Server\r\n"
        "Type 'help' for commands.\r\n") != 0 ||
        send_prompt(ssh, &state) != 0) {
        return -1;
    }

    while (keep_running) {
        byte ch;
        int rc = wolfSSH_stream_read(ssh, &ch, 1);

        if (rc <= 0) {
            break;
        }

        if (ch == 0x03) {
            line_len = 0;
            line[0] = '\0';
            recalled_cooked_line = 0;
            history_reset_browse(&history);
            if (echo_input && send_text(ssh, "^C\r\n") != 0) {
                return -1;
            }
            if (send_prompt(ssh, &state) != 0) {
                return -1;
            }
            continue;
        }

        if (ch == 0x1B) {
            byte seq[2];
            const char* recalled = NULL;

            rc = wolfSSH_stream_read(ssh, &seq[0], 1);
            if (rc <= 0) {
                break;
            }
            rc = wolfSSH_stream_read(ssh, &seq[1], 1);
            if (rc <= 0) {
                break;
            }

            if (seq[0] == '[' && seq[1] == 'A') {
                recalled = history_prev(&history);
            }
            else if (seq[0] == '[' && seq[1] == 'B') {
                recalled = history_next(&history);
                if (recalled == NULL) {
                    line_len = 0;
                    line[0] = '\0';
                    if (echo_input && redraw_line(ssh, &state, line) != 0) {
                        return -1;
                    }
                }
            }
            else {
                continue;
            }

            if (recalled != NULL) {
                strncpy(line, recalled, sizeof(line) - 1);
                line[sizeof(line) - 1] = '\0';
                line_len = (int)strlen(line);
                if (echo_input) {
                    if (redraw_line(ssh, &state, line) != 0) {
                        return -1;
                    }
                }
                else {
                    recalled_cooked_line = 1;
                }
            }
            else if (!echo_input) {
                recalled_cooked_line = 1;
            }
            continue;
        }

        if (ch == '\r' || ch == '\n') {
            line[line_len] = '\0';
            history_add(&history, line);

            if (recalled_cooked_line) {
                if (send_text(ssh, "\033[1A\r\033[2K") != 0 ||
                    send_prompt(ssh, &state) != 0 ||
                    send_text(ssh, line) != 0 ||
                    send_text(ssh, "\r\n") != 0) {
                    return -1;
                }
            }
            else if (echo_input) {
                if (send_text(ssh, "\r\n") != 0) {
                    return -1;
                }
            }

            if (run_command(ssh, config, &state, line, &keep_running) != 0) {
                return -1;
            }
            line_len = 0;
            line[0] = '\0';
            recalled_cooked_line = 0;
            if (keep_running && send_prompt(ssh, &state) != 0) {
                return -1;
            }
            continue;
        }

        if (ch == 0x7F || ch == 0x08) {
            if (line_len > 0) {
                --line_len;
                line[line_len] = '\0';
                recalled_cooked_line = 0;
                history_reset_browse(&history);
                if (echo_input && send_text(ssh, "\b \b") != 0) {
                    return -1;
                }
            }
            continue;
        }

        if (isprint(ch) && line_len < (int)sizeof(line) - 1) {
            line[line_len++] = (char)ch;
            recalled_cooked_line = 0;
            if (echo_input && send_all(ssh, &ch, 1) != 0) {
                return -1;
            }
            history_reset_browse(&history);
        }
    }

    return 0;
}

static int exec_command(WOLFSSH* ssh, const PspSshServerConfig* config,
                        const char* command)
{
    ShellState state;
    char line[PSP_SSH_MAX_LINE];
    int keep_running = 1;
    int rc;

    if (command == NULL || command[0] == '\0') {
        return send_text(ssh, "exec: empty command\r\n");
    }

    strncpy(state.cwd, "ms0:/", sizeof(state.cwd) - 1);
    state.cwd[sizeof(state.cwd) - 1] = '\0';

    strncpy(line, command, sizeof(line) - 1);
    line[sizeof(line) - 1] = '\0';

    rc = run_command(ssh, config, &state, line, &keep_running);
    wolfSSH_stream_exit(ssh, rc == 0 ? 0 : 1);
    return rc;
}

static int create_listen_socket(int port)
{
    int fd;
    int one = 1;
    struct sockaddr_in addr;

    fd = sceNetInetSocket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return fd;
    }

    sceNetInetSetsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);

    if (sceNetInetBind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        sceNetInetClose(fd);
        return -1;
    }

    if (sceNetInetListen(fd, PSP_SSH_LIST_BACKLOG) < 0) {
        sceNetInetClose(fd);
        return -1;
    }

    return fd;
}

static int wait_for_client(int fd)
{
    fd_set read_fds;
    struct SceNetInetTimeval timeout;
    int rc;

    FD_ZERO(&read_fds);
    FD_SET(fd, &read_fds);

    timeout.tv_sec = 0;
    timeout.tv_usec = 250000;

    rc = sceNetInetSelect(fd + 1, &read_fds, NULL, NULL, &timeout);
    if (rc < 0) {
        printf("listen select fd=%d rc=%d err=0x%08X\n",
               fd, rc, (unsigned int)sceNetInetGetErrno());
        return -1;
    }

    return rc > 0 ? 1 : 0;
}

static int wait_for_socket(int fd, int want_write)
{
    fd_set read_fds;
    fd_set write_fds;
    struct SceNetInetTimeval timeout;
    int rc;

    FD_ZERO(&read_fds);
    FD_ZERO(&write_fds);
    if (want_write) {
        FD_SET(fd, &write_fds);
    }
    else {
        FD_SET(fd, &read_fds);
    }

    timeout.tv_sec = 10;
    timeout.tv_usec = 0;

    rc = sceNetInetSelect(fd + 1,
                          want_write ? NULL : &read_fds,
                          want_write ? &write_fds : NULL,
                          NULL,
                          &timeout);
    if (rc <= 0) {
        printf("select fd=%d rc=%d err=0x%08X\n",
               fd, rc, (unsigned int)sceNetInetGetErrno());
        return -1;
    }

    return 0;
}

static int accept_ssh_session(WOLFSSH* ssh, int client_fd)
{
    int rc;
    int err;

    do {
        rc = wolfSSH_accept(ssh);
        if (rc == WS_SUCCESS || rc == WS_SCP_COMPLETE) {
            return rc;
        }
        if (rc == WS_SCP_INIT) {
            printf("SCP transfer started\n");
            continue;
        }

        err = wolfSSH_get_error(ssh);
        printf("accept progress rc=%d err=%s (%d)\n",
               rc, wolfSSH_ErrorToName(err), err);

        if (err == WS_WANT_READ || err == WS_AUTH_PENDING) {
            if (wait_for_socket(client_fd, 0) != 0) {
                return rc;
            }
        }
        else if (err == WS_WANT_WRITE) {
            if (wait_for_socket(client_fd, 1) != 0) {
                return rc;
            }
        }
        else {
            return rc;
        }
    } while (1);
}

static int handle_client(WOLFSSH_CTX* ctx, AuthConfig* auth,
                         const PspSshServerConfig* config, int client_fd)
{
    WOLFSSH* ssh;
    ChannelReqContext req;
    int rc;
    int session_rc;

    memset(&req, 0, sizeof(req));

    printf("allocating SSH session\n");
    ssh = wolfSSH_new(ctx);
    if (ssh == NULL) {
        printf("wolfSSH_new failed\n");
        return -1;
    }

    printf("setting fd/callback contexts fd=%d\n", client_fd);
    wolfSSH_set_fd(ssh, client_fd);
    wolfSSH_SetIOReadCtx(ssh, (void*)(intptr_t)client_fd);
    wolfSSH_SetIOWriteCtx(ssh, (void*)(intptr_t)client_fd);
    wolfSSH_SetUserAuthCtx(ssh, auth);
    wolfSSH_SetChannelReqCtx(ssh, (void*)&req);

    printf("starting SSH accept\n");
    rc = accept_ssh_session(ssh, client_fd);
    if (rc == WS_SUCCESS || rc == WS_SCP_COMPLETE) {
        WS_SessionType session_type = wolfSSH_GetSessionType(ssh);
        const char* command = wolfSSH_GetSessionCommand(ssh);

        printf("SSH accept ok, session type=%d\n", session_type);

        if (rc == WS_SCP_COMPLETE) {
            printf("SCP transfer complete\n");
            rc = 0;
        }
        else if (session_type == WOLFSSH_SESSION_EXEC) {
            rc = exec_command(ssh, config, command);
        }
        else {
            rc = interactive_shell(ssh, config, req.shell_has_pty);
        }

        printf("session ended rc=%d\n", rc);
    }
    else {
        int err = wolfSSH_get_error(ssh);
        printf("SSH accept failed rc=%d err=%s (%d)\n",
               rc, wolfSSH_ErrorToName(err), err);
        rc = -1;
    }

    session_rc = rc;
    printf("shutting down SSH session\n");
    rc = wolfSSH_shutdown(ssh);
    printf("wolfSSH_shutdown rc=%d err=%s (%d)\n",
           rc, wolfSSH_ErrorToName(wolfSSH_get_error(ssh)),
           wolfSSH_get_error(ssh));
    wolfSSH_free(ssh);
    return session_rc;
}

int psp_ssh_server_run(const PspSshServerConfig* config,
                       PspSshShouldExit should_exit)
{
    WOLFSSH_CTX* ctx = NULL;
    AuthConfig auth;
    byte* host_key = NULL;
    word32 host_key_sz = 0;
    int listen_fd = -1;
    int result = -1;

    if (config == NULL) {
        return -1;
    }

    printf("Loading host key: %s\n", config->hostkey_path);
    if (load_file(config->hostkey_path, &host_key, &host_key_sz) != 0) {
        printf("Could not load DER host key.\n");
        return -1;
    }

    if (wolfSSH_Init() != WS_SUCCESS) {
        printf("wolfSSH_Init failed.\n");
        free(host_key);
        return -1;
    }

    ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, NULL);
    if (ctx == NULL) {
        printf("wolfSSH_CTX_new failed.\n");
        goto cleanup;
    }

    wolfSSH_SetIORecv(ctx, ssh_recv_cb);
    wolfSSH_SetIOSend(ctx, ssh_send_cb);
    wolfSSH_SetUserAuth(ctx, user_auth_cb);
    wolfSSH_CTX_SetChannelReqShellCb(ctx, channel_req_shell_cb);
    wolfSSH_CTX_SetChannelReqExecCb(ctx, channel_req_ok_cb);
    wolfSSH_CTX_SetAlgoListCipher(ctx,
        "aes128-gcm@openssh.com,aes256-gcm@openssh.com");
    wolfSSH_CTX_SetBanner(ctx, "PSP SSH Server");

    if (wolfSSH_CTX_UsePrivateKey_buffer(ctx, host_key, host_key_sz,
            WOLFSSH_FORMAT_ASN1) != WS_SUCCESS) {
        printf("wolfSSH failed to use host key.\n");
        goto cleanup;
    }

    auth.username = config->username;
    auth.password = config->password;

    listen_fd = create_listen_socket(config->port);
    if (listen_fd < 0) {
        printf("Could not listen on port %d.\n", config->port);
        goto cleanup;
    }

    printf("Listening on %s:%d\n",
           config->ip_address != NULL ? config->ip_address : "0.0.0.0",
           config->port);

    result = 0;
    while (should_exit == NULL || !should_exit()) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int ready;
        int client_fd;

        ready = wait_for_client(listen_fd);
        if (ready < 0) {
            continue;
        }
        if (ready == 0) {
            continue;
        }

        memset(&peer, 0, sizeof(peer));
        client_fd = sceNetInetAccept(listen_fd, (struct sockaddr*)&peer,
                                     &peer_len);
        if (client_fd < 0) {
            if (should_exit != NULL && should_exit()) {
                break;
            }
            printf("accept failed: 0x%08X\n", (unsigned int)client_fd);
            continue;
        }

        g_client_total++;
        ui_set_state(UI_STATE_CLIENT);
        ui_set_clients(1, g_client_total);
        printf("Client connected.\n");
        handle_client(ctx, &auth, config, client_fd);
        sceNetInetClose(client_fd);
        printf("Client disconnected.\n");
        ui_set_clients(0, g_client_total);
        ui_set_state(UI_STATE_LISTENING);
    }

cleanup:
    if (listen_fd >= 0) {
        sceNetInetClose(listen_fd);
    }
    if (ctx != NULL) {
        wolfSSH_CTX_free(ctx);
    }
    if (host_key != NULL) {
        free(host_key);
    }
    wolfSSH_Cleanup();
    return result;
}
