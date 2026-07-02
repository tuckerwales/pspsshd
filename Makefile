TARGET = psp-ssh
OBJS = src/main.o src/net.o src/ssh_server.o src/entropy.o src/posix_shims.o \
       src/ui.o

INCDIR = include
CFLAGS = -O2 -G0 -Wall -Wextra -DPSP_SSH_TITLE=\"PSP-SSH\" \
         -DPSP_SSH_BUILD_ID=\"$(shell date -u +%Y%m%d%H%M%S)\" \
         $(EXTRA_CFLAGS)
CXXFLAGS = $(CFLAGS) -fno-exceptions -fno-rtti
ASFLAGS = $(CFLAGS)

# Override these if wolfSSL/wolfSSH are installed outside the PSPSDK prefix:
#   make WOLFSSL_PREFIX=/path/to/psp/wolfssl WOLFSSH_PREFIX=/path/to/psp/wolfssh
WOLFSSL_PREFIX ?= $(PSPDEV)/psp
WOLFSSH_PREFIX ?= $(PSPDEV)/psp
INCDIR += $(WOLFSSL_PREFIX)/include $(WOLFSSH_PREFIX)/include
LIBDIR += $(WOLFSSH_PREFIX)/lib $(WOLFSSL_PREFIX)/lib

LIBS = -lwolfssh -lwolfssl -lpspnet_inet -lpsputility -lpspsemaphore_660 \
       -lpsppower

BUILD_PRX = 1
EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = PSP SSH Server
PSP_EBOOT_ICON = assets/ICON0.PNG

PSPSDK ?= $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
