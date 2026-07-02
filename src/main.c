#include <pspkernel.h>
#include <pspdebug.h>
#include <pspctrl.h>
#include <pspdisplay.h>
#include <psppower.h>
#include <string.h>

#include "config.h"
#include "net.h"
#include "ssh_server.h"
#include "ui.h"

#ifndef PSP_SSH_BUILD_ID
#define PSP_SSH_BUILD_ID "unknown"
#endif

PSP_MODULE_INFO("PSPSSH", PSP_MODULE_USER, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
PSP_HEAP_SIZE_KB(-256);

#define printf ui_logf

static volatile int g_exit_requested = 0;

static int exit_callback(int arg1, int arg2, void* common)
{
    (void)arg1;
    (void)arg2;
    (void)common;
    g_exit_requested = 1;
    sceKernelExitGame();
    return 0;
}

static int callback_thread(SceSize args, void* argp)
{
    (void)args;
    (void)argp;

    int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, NULL);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}

static void setup_callbacks(void)
{
    SceUID thid = sceKernelCreateThread("update_thread", callback_thread,
                                        0x11, 0xFA0, 0, 0);
    if (thid >= 0) {
        sceKernelStartThread(thid, 0, 0);
    }
}

static void set_performance_clocks(void)
{
    int rc = scePowerSetClockFrequency(333, 333, 166);

    if (rc < 0) {
        printf("Clock boost failed: 0x%08X\n", (unsigned int)rc);
    }
    else {
        printf("Clock: CPU %d MHz, bus %d MHz\n",
               scePowerGetCpuClockFrequencyInt(),
               scePowerGetBusClockFrequencyInt());
    }
}

static int should_exit(void)
{
    SceCtrlData pad;

    if (g_exit_requested) {
        return 1;
    }

    memset(&pad, 0, sizeof(pad));
    if (sceCtrlPeekBufferPositive(&pad, 1) > 0 &&
        (pad.Buttons & PSP_CTRL_START) != 0) {
        g_exit_requested = 1;
    }

    /* The idle accept loop polls this ~4x/second; refresh the display here so
     * the status LED keeps pulsing while we wait for a client. */
    ui_render();

    return g_exit_requested != 0;
}

int main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;

    char ip[32] = {0};
    PspSshServerConfig ssh_config;

    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);
    setup_callbacks();

    ui_init();
    ui_set_build(PSP_SSH_BUILD_ID);
    ui_set_state(UI_STATE_BOOT);

    printf("PSP SSH Server");
    printf("Build: %s", PSP_SSH_BUILD_ID);
    set_performance_clocks();

    ui_set_state(UI_STATE_NET);
    if (psp_net_init(PSP_SSH_NET_CONFIG, ip, sizeof(ip)) != 0) {
        ui_set_state(UI_STATE_ERROR);
        printf("Network setup failed.");
        printf("Check that Wi-Fi is enabled and profile %d exists.",
               PSP_SSH_NET_CONFIG);
        sceKernelSleepThread();
        return 1;
    }

    memset(&ssh_config, 0, sizeof(ssh_config));
    ssh_config.username = PSP_SSH_USERNAME;
    ssh_config.password = PSP_SSH_PASSWORD;
    ssh_config.hostkey_path = PSP_SSH_HOSTKEY_PATH;
    ssh_config.ip_address = ip;
    ssh_config.port = PSP_SSH_PORT;

    ui_set_network(ip, ssh_config.port, ssh_config.username);
    printf("Connect: ssh -p %d %s@%s", ssh_config.port, ssh_config.username,
           ip);

    ui_set_state(UI_STATE_LISTENING);
    psp_ssh_server_run(&ssh_config, should_exit);
    psp_net_shutdown();

    ui_set_state(UI_STATE_STOPPED);
    printf("Server stopped. Press HOME to quit.");
    sceKernelSleepThread();
    return 0;
}
