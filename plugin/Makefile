#---------------------------------------------------------------------------------
# SW2Tide background player (kaiHEN plugin), in two parts, as SW2Transfer's:
#   sw2tide-plugin.nso  the wrapper (wrapper_main.cpp): kaiHEN starts it at boot from
#                       /kaihen/plugins/sw2tide.nso; it loads, runs and reloads the core.
#   sw2tide-core.nro    the core (core_main.c): player, TIDAL and phone remote, no screen.
#                       Lives at /switch/sw2tide/plugin/sw2tide-core.nro; replacing it
#                       and creating /switch/sw2tide/plugin-restart updates it live.
#
#   make -C plugin          (from the repo: builds both into plugin/)
#---------------------------------------------------------------------------------
include $(DEVKITPRO)/libounce/switch2_rules
ROOT     := ..
BUILD    := build
APP_VERSION := $(shell sed -n 's/^APP_VERSION[[:space:]]*:=[[:space:]]*//p' $(ROOT)/Makefile.in)
# stable, so the app only rewrites the installed wrapper when it really changed
BUILD_ID := $(APP_VERSION)
ARCH     := $(SWITCH2_CPU) -mtp=soft -fPIE
CFLAGS   := -g -Wall -O2 -ffunction-sections -fdata-sections $(ARCH) -D__SWITCH__ -DSW2_PLUGIN \
            -DAPP_VERSION=\"$(APP_VERSION)\" -DBUILD_ID=\"$(BUILD_ID)\" \
            -I$(ROOT)/source -I$(ROOT)/third_party -I$(LIBNX)/include -I$(PORTLIBS_SWITCH2)/include -I$(PORTLIBS)/include
ifeq ($(DEV),1)
CFLAGS   += -DSW2_DEV
endif
CXXFLAGS := $(CFLAGS) -std=gnu++17
LDFLAGS  := -specs=$(LIBNX)/switch.specs -g $(ARCH) -Wl,--gc-sections
LIBDIRS  := -L$(PORTLIBS_SWITCH2)/lib -L$(PORTLIBS)/lib -L$(LIBNX)/lib
CORE_LIBS := -lavformat -lavcodec -lswresample -lavutil -ldav1d -lcurl -ljansson -lbz2 -lz -lm -lounce_core
WRAPPER_LIBS := -lkaihen_plugin -lounce_core

CORE_SRCS := core_main.c core_link.c core_harness.c $(addprefix $(ROOT)/source/,player.c tidal.c net.c remote.c sort.c eq.c outvol.c qrcodegen.c)
CORE_OBJS := $(addprefix $(BUILD)/,$(notdir $(CORE_SRCS:.c=.o))) $(BUILD)/assets.o
vpath %.c . $(ROOT)/source

all: sw2tide-plugin.nso sw2tide-core.nro

$(BUILD)/%.o: %.c Makefile
	@mkdir -p $(BUILD)
	@echo $(notdir $<)
	@$(CC) -MMD -MP $(CFLAGS) -c $< -o $@

$(BUILD)/assets.c: $(ROOT)/romfs/remote.html
	@mkdir -p $(BUILD)
	@python3 -c "import sys;d=open(sys.argv[1],'rb').read();print('#include <stddef.h>\nconst unsigned char asset_remote_html[]={'+','.join(str(b) for b in d)+'};\nconst size_t asset_remote_html_size=%d;'%len(d))" $< > $@

$(BUILD)/assets.o: $(BUILD)/assets.c
	@$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/core.elf: $(CORE_OBJS)
	@echo linking core
	@$(CC) $(LDFLAGS) $^ $(LIBDIRS) $(CORE_LIBS) -o $@

sw2tide-core.nro: $(BUILD)/core.elf
	@elf2nro $< $@
	@echo built ... $@

$(BUILD)/wrapper_main.o: wrapper_main.cpp Makefile
	@mkdir -p $(BUILD)
	@$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/wrapper_entry.o: wrapper_entry.S
	@$(CC) $(ARCH) -c $< -o $@
$(BUILD)/wrapper.elf: $(BUILD)/wrapper_main.o $(BUILD)/wrapper_entry.o
	@$(CXX) $(LDFLAGS) $^ $(LIBDIRS) $(WRAPPER_LIBS) -o $@
sw2tide-plugin.nso: $(BUILD)/wrapper.elf
	@elf2nso $< $@
	@echo built ... $@

clean:
	@rm -rf $(BUILD) sw2tide-plugin.nso sw2tide-core.nro
-include $(BUILD)/*.d
