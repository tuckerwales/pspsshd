#include <pspkernel.h>
#include <pspdebug.h>
#include <pspnet.h>
#include <pspnet_apctl.h>
#include <pspnet_inet.h>
#include <psputility.h>
#include <psputility_netmodules.h>
#include <string.h>

#include "net.h"
#include "ui.h"

#define printf ui_logf

static int g_net_ready = 0;

static int check_psp_call(const char* label, int rc)
{
    if (rc < 0) {
        printf("%s failed: 0x%08X\n", label, rc);
        return -1;
    }

    return 0;
}

int psp_net_init(int config_id, char* ip_out, int ip_out_len)
{
    int rc;
    int state = 0;
    int last_state = -1;

    if (ip_out != NULL && ip_out_len > 0) {
        ip_out[0] = '\0';
    }

    printf("Loading network modules...\n");
    if (check_psp_call("sceUtilityLoadNetModule(COMMON)",
            sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON)) != 0) {
        return -1;
    }
    if (check_psp_call("sceUtilityLoadNetModule(INET)",
            sceUtilityLoadNetModule(PSP_NET_MODULE_INET)) != 0) {
        return -1;
    }

    printf("Initializing network stack...\n");
    if (check_psp_call("sceNetInit", sceNetInit(128 * 1024, 42, 0, 42, 0)) != 0) {
        return -1;
    }
    if (check_psp_call("sceNetInetInit", sceNetInetInit()) != 0) {
        return -1;
    }
    if (check_psp_call("sceNetApctlInit", sceNetApctlInit(0x8000, 48)) != 0) {
        return -1;
    }

    printf("Connecting using network profile %d...\n", config_id);
    rc = sceNetApctlConnect(config_id);
    if (check_psp_call("sceNetApctlConnect", rc) != 0) {
        return -1;
    }

    while (state != PSP_NET_APCTL_STATE_GOT_IP) {
        rc = sceNetApctlGetState(&state);
        if (check_psp_call("sceNetApctlGetState", rc) != 0) {
            return -1;
        }

        if (state != last_state) {
            printf("APCTL state: %d\n", state);
            last_state = state;
        }

        sceKernelDelayThread(250 * 1000);
    }

    if (ip_out != NULL && ip_out_len > 0) {
        union SceNetApctlInfo info;

        memset(&info, 0, sizeof(info));
        rc = sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &info);
        if (rc >= 0) {
            strncpy(ip_out, info.ip, (unsigned int)ip_out_len - 1);
            ip_out[ip_out_len - 1] = '\0';
        }
    }

    printf("Network ready. IP: %s\n",
           (ip_out != NULL && ip_out[0] != '\0') ? ip_out : "unknown");
    g_net_ready = 1;
    return 0;
}

void psp_net_shutdown(void)
{
    if (!g_net_ready) {
        return;
    }

    sceNetApctlDisconnect();
    sceNetApctlTerm();
    sceNetInetTerm();
    sceNetTerm();
    sceUtilityUnloadNetModule(PSP_NET_MODULE_INET);
    sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
    g_net_ready = 0;
}
