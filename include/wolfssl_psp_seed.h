#ifndef PSP_SSH_WOLFSSL_PSP_SEED_H
#define PSP_SSH_WOLFSSL_PSP_SEED_H

typedef unsigned char byte;
typedef unsigned int word32;

int psp_ssh_generate_seed(byte* output, word32 sz);

#endif
