TARGET = MP3Player
OBJS = main.o

CFLAGS = -O2 -G0 -Wall -std=gnu99
CXXFLAGS = $(CFLAGS) -fno-exceptions -fno-rtti
ASFLAGS = $(CFLAGS)

LIBS = -lpspmp3 -lpspaudio -lpsputility

EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = MP3 Player

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
