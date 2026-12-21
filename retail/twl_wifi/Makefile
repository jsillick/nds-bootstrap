ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

include $(DEVKITARM)/base_rules

# Modern Wi-Fi (WPA/WPA2) for Nintendo WFC of DS games. A flat binary that gets embedded into the Arm9 part of Luma:
#  twl_wifi: Runs on the ARM7 next to the game
BUILD	:=	build
OUT		:=	bin

# DHCP host name: the same as the system's.
HOST_NAME	?=	Nintendo 3DS
# Only for starting without nds-bootstrap (launcher.s).
STACK		?=	0x0DFFE000

CFLAGS	:=	-g -O2 -DNDEBUG -std=gnu11 -Wall -Wextra -Werror -ffreestanding -fomit-frame-pointer \
			-ffunction-sections -fdata-sections -Iinclude -DHOST_NAME='"$(HOST_NAME)"'
LDFLAGS	:=	-g -nostdlib -Wl,--gc-sections
# Only memcpy() and similar from newlib. There is no startup code and no system
LIBS	:=	-lc -lgcc

WIFI	:=	$(addprefix source/wifi/,ar6k_boot.c ar6k_htc.c ar6k_sdio.c ar6k_wmi.c net.c wifi.c wpa.c wpa_crypto.c)
GAME_NET	:=	source/wifi/game_net.c source/arm7/game_wm.c source/arm7/game_nvram.c source/arm7/game_nvram_stack.s

# In the extra RAM that only the 3DS has, before nds-bootstrap's cache at LIMIT. The address can't be changed later.
# nds-bootstrap builds its own copy for the DSi with other values.
ADDRESS		?=	0x0DFCC000
LIMIT		?=	0x0DFE0000
ARM7		:=	-mcpu=arm7tdmi -mthumb -mthumb-interwork
ARM7_LD		:=	-T linker_arm7.ld -Wl,--defsym=__run_start__=$(ADDRESS) -Wl,--defsym=__run_limit__=$(LIMIT)
ARM7_FILES	:=	$(addprefix source/arm7/,host.c launcher.c launcher.s main.c tmio.c start.s) $(WIFI) $(GAME_NET)
ARM7_OBJ	:=	$(patsubst source/%,$(BUILD)/arm7/%.o,$(ARM7_FILES))

.PHONY: all clean

all: $(OUT)/twl_wifi.bin

clean:
	@rm -rf $(BUILD) $(OUT)

$(OUT)/%.bin: $(BUILD)/%.elf
	@mkdir -p $(@D)
	@$(OBJCOPY) -O binary $< $@
	@echo built ... $(notdir $@)

$(BUILD)/twl_wifi.elf: $(ARM7_OBJ) linker_arm7.ld
	@$(CC) $(ARM7) $(LDFLAGS) $(ARM7_LD) -Wl,-Map,$(BUILD)/twl_wifi.map $(ARM7_OBJ) $(LIBS) -o $@

$(BUILD)/arm7/%.c.o: source/%.c
	@mkdir -p $(@D)
	@echo $(notdir $<)
	@$(CC) $(CFLAGS) $(ARM7) -MMD -MP -c $< -o $@

$(BUILD)/arm7/%.s.o: source/%.s
	@mkdir -p $(@D)
	@echo $(notdir $<)
	@$(CC) $(ARM7) -x assembler-with-cpp -Iinclude -DSTACK=$(STACK) -c $< -o $@

-include $(ARM7_OBJ:.o=.d)
