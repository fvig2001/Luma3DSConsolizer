ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

include $(DEVKITARM)/base_rules

# Flat binary that gets embedded into the Arm9 part of Luma
TARGET	:=	agb_remote_input
BUILD	:=	build
OUT		:=	bin

# Unaligned accesses are not enabled in the AGB_FIRM kernel. ARMv5T is the newest version without instructions that
# need 8 byte alignment in this mode (ldrd, strd), which the compiler also uses for pairs of 32 bit values
ARCH	:=	-march=armv5t -marm -mfloat-abi=soft -mtp=soft
CFLAGS	:=	-g -std=gnu11 -Wall -Wextra -Werror -O2 $(ARCH) -mno-unaligned-access -ffreestanding \
			-fno-tree-loop-distribute-patterns -fomit-frame-pointer -ffunction-sections -fdata-sections -Iinclude -I../remote_input/include
LDFLAGS	:=	-g $(ARCH) -nostdlib -T linker.ld -Wl,--gc-sections,-Map,$(BUILD)/$(TARGET).map

SOURCES	:=	$(wildcard source/*.c source/*.s)
OBJECTS	:=	$(patsubst source/%,$(BUILD)/%.o,$(SOURCES))

.PHONY: all clean

all: $(OUT)/$(TARGET).bin

clean:
	@rm -rf $(BUILD) $(OUT)

$(OUT)/$(TARGET).bin: $(BUILD)/$(TARGET).elf
	@mkdir -p $(@D)
	@$(OBJCOPY) -O binary $< $@
	@echo built ... $(notdir $@)

$(BUILD)/$(TARGET).elf: $(OBJECTS) linker.ld
	@$(CC) $(LDFLAGS) $(OBJECTS) -lgcc -o $@

$(BUILD)/%.c.o: source/%.c
	@mkdir -p $(@D)
	@echo $(notdir $<)
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/%.s.o: source/%.s
	@mkdir -p $(@D)
	@echo $(notdir $<)
	@$(CC) $(ARCH) -x assembler-with-cpp -c $< -o $@

-include $(OBJECTS:.o=.d)
