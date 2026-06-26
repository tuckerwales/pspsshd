#ifndef PSP_SSH_NET_H
#define PSP_SSH_NET_H

int psp_net_init(int config_id, char* ip_out, int ip_out_len);
void psp_net_shutdown(void);

#endif
