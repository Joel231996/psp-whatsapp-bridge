TARGET = pspwhatsapp
OBJS   = main.o

INCDIR  =
PSP_KEY := $(shell cat ../secret.key 2>/dev/null)
ifeq ($(PSP_KEY),)
$(error Falta ../secret.key (la crea el proyecto; compila desde la raiz montada))
endif
CFLAGS  = -O2 -G0 -Wall -DPSP_KEY=\"$(PSP_KEY)\"
ifneq ($(SERVER_IP),)
CFLAGS += -DSERVER_IP=\"$(SERVER_IP)\"
endif
CXXFLAGS = $(CFLAGS) -fno-exceptions -fno-rtti
ASFLAGS = $(CFLAGS)

BUILD_PRX = 1

LIBDIR  =
LDFLAGS =
LIBS    = -lturbojpeg -lpspusb -lpspusbcam -lpspgu -lpsputility -lpspwlan -lpsprtc -lpspaudio -lpsppower -lm

EXTRA_TARGETS   = EBOOT.PBP
PSP_EBOOT_TITLE = PSP WhatsApp
PSP_EBOOT_ICON  = ICON0.PNG
PSP_EBOOT_PIC1  = PIC1.PNG

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
