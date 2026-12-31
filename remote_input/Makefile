ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

include $(DEVKITARM)/base_rules

# Remote input over Wi-Fi for DS and GBA games. Flat binaries that get embedded into the Arm9 part of Luma:
#  twl_remote_input: Everything for DS games. Runs on the ARM7
#  agb_wifi:         The Wi-Fi code for GBA games. Runs on the Arm11, gets called by agb_remote_input
BUILD	:=	build
OUT		:=	bin

# 1: Status reports over the network, see game_net.h.
GAME_NET_DEBUG_REPORTS ?= 0
CFLAGS	:=	-g -O2 -DNDEBUG -std=gnu11 -Wall -Wextra -Werror -ffreestanding -fomit-frame-pointer \
			-ffunction-sections -fdata-sections -Iinclude -DGAME_NET_DEBUG_REPORTS=$(GAME_NET_DEBUG_REPORTS)
LDFLAGS	:=	-g -nostdlib -Wl,--gc-sections
# Only memcpy() and similar from newlib. There is no startup code and no system
LIBS	:=	-lc -lgcc

WIFI	:=	$(addprefix source/wifi/,ar6k_boot.c ar6k_htc.c ar6k_sdio.c ar6k_wmi.c input_redirection.c net.c wifi.c wpa.c \
			wpa_crypto.c)
GAME_NET	:=	source/wifi/game_net.c source/arm7/game_wm.c

# In the extra RAM that only the 3DS has. The address can't be changed later
ADDRESS		:=	0x0DFCC000
ARM7		:=	-mcpu=arm7tdmi -mthumb -mthumb-interwork
ARM7_LD		:=	-T linker_arm7.ld -Wl,--defsym=__run_start__=$(ADDRESS)
ARM7_FILES	:=	$(addprefix source/arm7/,host.c launcher.c launcher.s main.c tmio.c start.s) $(WIFI) $(GAME_NET)
ARM7_OBJ	:=	$(patsubst source/%,$(BUILD)/arm7/%.o,$(ARM7_FILES))

# Works at any address. Unaligned accesses are not enabled in the AGB_FIRM kernel. ARMv5T is the newest version without
# instructions that need 8 byte alignment in this mode (ldrd, strd), which the compiler also uses for pairs of 32 bit values
ARM11		:=	-march=armv5t -marm -mfloat-abi=soft -mtp=soft -mno-unaligned-access -fPIE -fvisibility=hidden -D__ARM11__
ARM11_LD	:=	-T linker_arm11.ld -pie -Wl,--no-dynamic-linker,-z,notext
ARM11_FILES	:=	$(addprefix source/arm11/,main.c tmio.c start.s) $(WIFI)
ARM11_OBJ	:=	$(patsubst source/%,$(BUILD)/arm11/%.o,$(ARM11_FILES))

.PHONY: all clean

all: $(OUT)/twl_remote_input.bin $(OUT)/agb_wifi.bin

clean:
	@rm -rf $(BUILD) $(OUT)

$(OUT)/%.bin: $(BUILD)/%.elf
	@mkdir -p $(@D)
	@$(OBJCOPY) -O binary $< $@
	@echo built ... $(notdir $@)

$(BUILD)/twl_remote_input.elf: $(ARM7_OBJ) linker_arm7.ld
	@$(CC) $(ARM7) $(LDFLAGS) $(ARM7_LD) -Wl,-Map,$(BUILD)/twl_remote_input.map $(ARM7_OBJ) $(LIBS) -o $@

# start.s can only handle one type of relocation, and newlib for newer Arm versions has unaligned accesses
$(BUILD)/agb_wifi.elf: $(ARM11_OBJ) linker_arm11.ld
	@$(CC) $(ARM11) $(LDFLAGS) $(ARM11_LD) -Wl,-Map,$(BUILD)/agb_wifi.map $(ARM11_OBJ) $(LIBS) -o $@.tmp
	@if $(PREFIX)readelf -rW $@.tmp | grep R_ARM_ | grep -qv R_ARM_RELATIVE; then echo "Error: Unsupported relocation"; exit 1; fi
	@if ! $(PREFIX)readelf -A $@.tmp | grep -qE 'Tag_CPU_arch: v(4T|5T)$$'; then echo "Error: Not for ARMv5T"; exit 1; fi
	@mv $@.tmp $@

$(BUILD)/arm7/%.c.o: source/%.c
	@mkdir -p $(@D)
	@echo $(notdir $<)
	@$(CC) $(CFLAGS) $(ARM7) -MMD -MP -c $< -o $@

$(BUILD)/arm7/%.s.o: source/%.s
	@mkdir -p $(@D)
	@echo $(notdir $<)
	@$(CC) $(ARM7) -x assembler-with-cpp -Iinclude -c $< -o $@

$(BUILD)/arm11/%.c.o: source/%.c
	@mkdir -p $(@D)
	@echo $(notdir $<)
	@$(CC) $(CFLAGS) $(ARM11) -MMD -MP -c $< -o $@

$(BUILD)/arm11/%.s.o: source/%.s
	@mkdir -p $(@D)
	@echo $(notdir $<)
	@$(CC) $(ARM11) -x assembler-with-cpp -Iinclude -c $< -o $@

-include $(ARM7_OBJ:.o=.d) $(ARM11_OBJ:.o=.d)
