#ifndef PSP_SSH_UI_H
#define PSP_SSH_UI_H

/*
 * On-device graphical interface for the PSP SSH server.
 *
 * Replaces the plain pspDebugScreen text output with a rendered 480x272
 * dashboard: a header with a live status LED, connection/session info panels,
 * the ready-to-paste ssh command, and a scrolling activity log.
 *
 * The whole thing is a software framebuffer renderer (no pspgu required); the
 * pure drawing core is host-portable so it can be previewed off-device.
 */

typedef enum {
    UI_STATE_BOOT = 0,   /* powering up, before the network is ready   */
    UI_STATE_NET,        /* bringing up Wi-Fi / waiting for an IP       */
    UI_STATE_LISTENING,  /* idle, waiting for an incoming connection    */
    UI_STATE_CLIENT,     /* a client session is in progress             */
    UI_STATE_STOPPED,    /* server has been stopped                     */
    UI_STATE_ERROR       /* a fatal error occurred                      */
} UiState;

/* Bring up the display and paint the initial frame. Call once at startup. */
void ui_init(void);

/* Update the coarse server state shown by the LED and status badge. */
void ui_set_state(UiState state);

/* Record the build identifier shown in the footer. */
void ui_set_build(const char* build_id);

/* Record the network details shown in the info panels and ssh command. */
void ui_set_network(const char* ip, int port, const char* user);

/* Update the connection counters (currently active, total seen). */
void ui_set_clients(int active, int total);

/* Append a line to the activity log (printf-style). Redraws the screen. */
void ui_logf(const char* fmt, ...);

/* Recomposite and present the current model. Safe to call at any time. */
void ui_render(void);

#endif /* PSP_SSH_UI_H */
