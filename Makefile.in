#---------------------------------------------------------------------------------
# SW2Tide for hbmenu (Switch 2 homebrew, kaiHEN): devkitPro + ounce-devkit.
#   export DEVKITPRO=/opt/devkitpro && make
# make DEV=1 adds the developer test harness (never in a release).
# make SW1=1 builds against plain libnx instead (compile checks only).
#---------------------------------------------------------------------------------
.SUFFIXES:
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif
TOPDIR ?= $(CURDIR)
ifeq ($(SW1),1)
include $(DEVKITPRO)/libnx/switch_rules
CPUFLAGS := -march=armv8-a+crc+crypto -mtune=cortex-a57
else
include $(DEVKITPRO)/libounce/switch2_rules
CPUFLAGS := $(SWITCH2_CPU)
endif

APP_TITLE	:=	SW2Tide
APP_AUTHOR	:=	Rodpad
APP_VERSION	:=	0.92

TARGET		:=	sw2tide
BUILD		:=	build
SOURCES		:=	source
DATA		:=	data
INCLUDES	:=	source third_party
ROMFS		:=	romfs
ICON		:=	icon.jpg

ARCH	:=	$(CPUFLAGS) -mtp=soft -fPIE
CFLAGS	:=	-g -Wall -O2 -ffunction-sections $(ARCH) $(DEFINES)
CFLAGS	+=	$(INCLUDE) -D__SWITCH__ -DAPP_VERSION=\"$(APP_VERSION)\"
# make DEV=1: a developer build, with the test harness (source/harness.h). Releases are built
# without it. Use a BUILD folder of its own for each kind: objects are not rebuilt on a change.
ifeq ($(DEV),1)
CFLAGS	+=	-DSW2_DEV
endif
CXXFLAGS	:= $(CFLAGS) -std=gnu++17
ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)
LIBS	:= -lavformat -lavcodec -lswresample -lavutil -ldav1d -lcurl -ljansson -lbz2 -lz -lm -lnx
LIBDIRS	:= $(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))
export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) $(foreach dir,$(DATA),$(CURDIR)/$(dir))
export DEPSDIR	:=	$(CURDIR)/$(BUILD)
CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
export LD	:=	$(CC)
export OFILES	:=	$(CFILES:.c=.o)
export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(CURDIR)/$(BUILD)
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export APP_ICON := $(TOPDIR)/$(ICON)
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp --romfsdir=$(CURDIR)/$(ROMFS)

.PHONY: $(BUILD) clean all
all: $(BUILD)
$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@# The background player (plugin/), carried in romfs so the app installs and updates it.
	@$(MAKE) --no-print-directory -C $(CURDIR)/plugin
	@mkdir -p $(CURDIR)/$(ROMFS)/plugin
	@cmp -s $(CURDIR)/plugin/sw2tide-core.nro $(CURDIR)/$(ROMFS)/plugin/sw2tide-core.nro || cp $(CURDIR)/plugin/sw2tide-core.nro $(CURDIR)/$(ROMFS)/plugin/
	@cmp -s $(CURDIR)/plugin/sw2tide-plugin.nso $(CURDIR)/$(ROMFS)/plugin/sw2tide-plugin.nso || cp $(CURDIR)/plugin/sw2tide-plugin.nso $(CURDIR)/$(ROMFS)/plugin/
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
clean:
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf
else
.PHONY: all
DEPENDS	:=	$(OFILES:.o=.d)
all	:	$(OUTPUT).nro
$(OUTPUT).nro	:	$(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf	:	$(OFILES)
-include $(DEPENDS)
endif
