# make            builds the Wii program into build/apps/hi-wii
# make linux      builds it for this computer, for testing
# make SAN=1 ...  with checks of memory use (linux only)
DEVKITPRO ?= $(abspath ../../toolchain/opt/devkitpro)
DEVKITPPC ?= $(DEVKITPRO)/devkitPPC
CA ?= ../hi/internal/proto/ca.pem
export DEVKITPRO DEVKITPPC

SRC := $(filter-out source/main_%.c source/plat_%.c,$(wildcard source/*.c))
QJS := quickjs.c libregexp.c libunicode.c dtoa.c
TLS := $(notdir $(wildcard third_party/mbedtls/library/*.c))
INC := -Isource -Ithird_party/mbedtls/include -Ithird_party/mbedtls/library -Ithird_party/quickjs
DEF := -D_GNU_SOURCE -DMBEDTLS_CONFIG_FILE='"hi_tls_config.h"' -DQUICKJS_NG_BUILD
GEN := source/prelude_js.h source/dash_html.h source/blowfish_pi.h
, := ,
WARN := -Wall -Wextra -Wno-unused-parameter
LIBWARN := -w

MAKEFLAGS += --no-print-directory
all: wii

# ---- linux ----
SANFLAGS := -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
L := build/linux$(if $(SAN),-san)
LCC := gcc -std=gnu11 -g $(if $(SAN),$(SANFLAGS),-O2)
LDEF := $(DEF) -DHI_TEST $(XDEF)
LOBJ := $(patsubst source/%.c,$L/%.o,$(SRC) source/main_linux.c source/plat_linux.c) $(QJS:%.c=$L/qjs/%.o) $(TLS:%.c=$L/tls/%.o)
linux: $L/hi-wii
$L/hi-wii: $(LOBJ)
	$(LCC) -o $@ $^ -lpthread -lm
$L/qjs/%.o: third_party/quickjs/%.c
	@mkdir -p $(@D)
	$(LCC) $(LDEF) $(INC) $(LIBWARN) -c -o $@ $<
$L/tls/%.o: third_party/mbedtls/library/%.c source/hi_tls_config.h
	@mkdir -p $(@D)
	$(LCC) $(LDEF) $(INC) $(LIBWARN) -c -o $@ $<
$L/%.o: source/%.c $(wildcard source/*.h) $(GEN) $L/ca_pem.h
	@mkdir -p $(@D)
	$(LCC) $(LDEF) -I$L $(INC) $(WARN) -c -o $@ $<

# ---- wii ----
W := build/wii$(if $(TEST),-test)
WCC := $(DEVKITPPC)/bin/powerpc-eabi-gcc -std=gnu11 -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float -O2 -g -ffunction-sections -fdata-sections
WDEF := $(DEF) $(if $(TEST),-DHI_TEST) $(XDEF)
WINC := -I$W $(INC) -I$(DEVKITPRO)/libogc/include
WOBJ := $(patsubst source/%.c,$W/%.o,$(SRC) source/main_wii.c source/plat_wii.c) $W/restart_wii.o $(QJS:%.c=$W/qjs/%.o) $(TLS:%.c=$W/tls/%.o)
APP := $W/apps/hi-wii
wii: $(APP)/boot.dol $(APP)/meta.xml $(APP)/icon.png
$(APP)/boot.dol: $W/hi-wii.elf
	@mkdir -p $(@D)
	$(DEVKITPRO)/tools/bin/elf2dol $< $@
$(APP)/%: package/%
	@mkdir -p $(@D)
	cp $< $@
$W/hi-wii.elf: $(WOBJ)
	$(WCC) -o $@ $^ -Wl,--gc-sections -Wl,--wrap=__reload -Wl,-Map,$W/hi-wii.map -L$(DEVKITPRO)/libogc/lib/wii -lwiiuse -lbte -lfat -logc -lm
$W/qjs/%.o: third_party/quickjs/%.c source/qjs_wii.h
	@mkdir -p $(@D)
	$(WCC) $(WDEF) -include source/qjs_wii.h $(WINC) $(LIBWARN) -c -o $@ $<
$W/tls/%.o: third_party/mbedtls/library/%.c source/hi_tls_config.h
	@mkdir -p $(@D)
	$(WCC) $(WDEF) $(WINC) $(LIBWARN) -c -o $@ $<
$W/%.o: source/%.S
	@mkdir -p $(@D)
	$(WCC) -c -o $@ $<
$W/%.o: source/%.c $(wildcard source/*.h) $(GEN) $W/ca_pem.h
	@mkdir -p $(@D)
	$(WCC) $(WDEF) $(WINC) $(WARN) -c -o $@ $<

# ---- generated ----
%/ca_pem.h: $(CA) tools/gen-embed.py
	@mkdir -p $(@D)
	python3 tools/gen-embed.py $@ CA_DER=$(CA)
source/prelude_js.h: source/prelude.js tools/gen-embed.py
	python3 tools/gen-embed.py $@ PRELUDE=$<
source/dash_html.h: source/dash.html tools/gen-embed.py
	python3 tools/gen-embed.py $@ DASH_HTML=$<
source/blowfish_pi.h: tools/gen-blowfish.py
	python3 tools/gen-blowfish.py

clean:
	rm -rf build
.PRECIOUS: %/ca_pem.h
.PHONY: all linux wii clean
