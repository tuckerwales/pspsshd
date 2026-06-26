#ifndef PSP_SSH_SERVER_H
#define PSP_SSH_SERVER_H

typedef int (*PspSshShouldExit)(void);

typedef struct PspSshServerConfig {
    const char* username;
    const char* password;
    const char* hostkey_path;
    const char* ip_address;
    int port;
} PspSshServerConfig;

int psp_ssh_server_run(const PspSshServerConfig* config,
                       PspSshShouldExit should_exit);

#endif
