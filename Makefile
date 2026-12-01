# Miruro3DS (ani-cli for New 3DS) -> build/Miruro3DS.{3dsx,cia}
# `make linux-test` builds the host tests (scraper, downloads, touch controls preview).
DEVKITPRO ?= /opt/devkitpro
PREFIX    := $(DEVKITPRO)/devkitARM/bin/arm-none-eabi-
CC        := $(PREFIX)gcc
TOOLS     := $(DEVKITPRO)/tools/bin
MAKEROM   ?= /root/3ds-rc/tools/Project_CTR/makerom/bin/makerom
BANNERTOOL?= /root/3ds-rc/player/fourthtube/resource/tools/bannertool
FFMPEG    ?= /root/3ds-rc/player/ffmpeg-3ds
CABUNDLE  ?= /root/3ds-rc/netsurf/upstream/netsurf/resources/ca-bundle
OUT       ?= build

ARCH      := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS    := -O2 -g -ffunction-sections -fdata-sections $(ARCH) -D__3DS__ -DNDEBUG -D_GNU_SOURCE \
             -I$(DEVKITPRO)/libctru/include -I$(DEVKITPRO)/portlibs/3ds/include -I$(DEVKITPRO)/portlibs/3ds/include/freetype2 -Isrc -Ivp -I$(FFMPEG)/include \
             -Wall -Wno-unused-parameter -Wno-format-truncation
LDFLAGS   := -specs=3dsx.specs -g $(ARCH) -Wl,--gc-sections -Wl,-Map,$(OUT)/Miruro3DS.map \
             -L$(DEVKITPRO)/portlibs/3ds/lib -L$(DEVKITPRO)/libctru/lib
LIBS      := -L$(FFMPEG)/lib -lavformat -lavcodec -lswresample -lavutil -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lturbojpeg -lfreetype -lbz2 -lpng16 -lz -lcitro2d -lcitro3d -lctru -lm

SRC       := src/main3ds.c src/gui.c src/gx.c src/img.c src/net.c src/js.c src/scrape.c src/hls.c src/subs.c src/overlay.c src/ft.c src/ctrl.c src/dl.c src/upd.c vp/vp.c vp/vp_net.c
BLOCKLIST := 3ds/net-blocklist.S
OBJ       := $(patsubst %.c,$(OUT)/%.o,$(notdir $(SRC))) $(OUT)/net-blocklist.o
vpath %.c src vp

all: $(OUT)/Miruro3DS.3dsx $(OUT)/Miruro3DS.cia

$(OUT)/%.o: %.c $(wildcard src/*.h) vp/vp.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/net-blocklist.o: $(BLOCKLIST) 3ds/net-blocklist.bin
	@mkdir -p $(OUT)
	$(CC) $(ARCH) -D__3DS__ -c $< -o $@

$(OUT)/Miruro3DS.elf: $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

$(OUT)/romfs/ca-bundle: $(CABUNDLE)
	@mkdir -p $(OUT)/romfs
	cp $< $@

$(OUT)/romfs/NotoSans-SemiBold.ttf: 3ds/fonts/NotoSans-SemiBold.ttf
	@mkdir -p $(OUT)/romfs
	cp $< $@

ROMFS     := $(OUT)/romfs/ca-bundle $(OUT)/romfs/NotoSans-SemiBold.ttf

$(OUT)/Miruro3DS.smdh: 3ds/icon.png
	$(TOOLS)/smdhtool --create "Miruro3DS" "ani-cli for the New 3DS" "Miruro3DS" $< $@

$(OUT)/Miruro3DS.bnr: 3ds/banner.png 3ds/silence.wav
	$(BANNERTOOL) makebanner -i 3ds/banner.png -a 3ds/silence.wav -o $@

$(OUT)/Miruro3DS.3dsx: $(OUT)/Miruro3DS.elf $(OUT)/Miruro3DS.smdh $(ROMFS)
	$(TOOLS)/3dsxtool $< $@ --smdh=$(OUT)/Miruro3DS.smdh --romfs=$(OUT)/romfs

$(OUT)/Miruro3DS.cia: $(OUT)/Miruro3DS.elf $(OUT)/Miruro3DS.smdh $(OUT)/Miruro3DS.bnr $(ROMFS) 3ds/Miruro3DS.rsf
	cd $(OUT) && $(MAKEROM) -f cia -elf Miruro3DS.elf -rsf $(CURDIR)/3ds/Miruro3DS.rsf -icon Miruro3DS.smdh -banner Miruro3DS.bnr -o Miruro3DS.cia

linux-test:
	@mkdir -p $(OUT)
	gcc -O1 -g -Wall -Wno-unused-parameter -Isrc -o $(OUT)/t test/test_linux.c src/net.c src/js.c src/scrape.c src/hls.c src/subs.c $(BLOCKLIST) -lcurl -lpthread
	gcc -O1 -g -Wall -Wno-unused-parameter -Isrc -o $(OUT)/th test/test_home.c src/net.c src/js.c src/scrape.c src/hls.c $(BLOCKLIST) -lcurl -lpthread
	gcc -O1 -g -Wall -Wno-unused-parameter -Isrc -o $(OUT)/ts test/test_search.c src/net.c src/js.c src/scrape.c src/hls.c $(BLOCKLIST) -lcurl -lpthread
	gcc -O1 -g -Wall -Wno-unused-parameter -Wno-format-truncation -Isrc -o $(OUT)/td test/test_dl.c src/dl.c src/hls.c src/net.c $(BLOCKLIST) -lcurl -lpthread
	gcc -O1 -g -Wall -Wno-unused-parameter -Isrc -o $(OUT)/tc test/test_ctrl.c src/ctrl.c src/ft.c $$(pkg-config --cflags --libs freetype2) -lm

network-test:
	@mkdir -p $(OUT)
	gcc -O1 -g -Wall -Wno-unused-parameter -Isrc -o $(OUT)/tn test/test_network.c src/net.c src/js.c src/scrape.c src/hls.c $(BLOCKLIST) -lcurl -lpthread
	python3 test/test_network.py $(OUT)/tn

clean:
	rm -rf $(OUT)
.PHONY: all clean linux-test network-test
