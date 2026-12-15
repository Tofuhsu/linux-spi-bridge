BUILD   := build
SRCS    := $(wildcard src/*.c)
OBJS    := $(SRCS:src/%.c=$(BUILD)/%.o)
CC      := arm-none-eabi-gcc
CPU     := -mcpu=cortex-m4 -mthumb
CFLAGS  := $(CPU) -std=c11 -O2 -g3 -Wall -Wextra -Wconversion -Werror -ffreestanding -fno-tree-loop-distribute-patterns \
           -ffunction-sections -fdata-sections -fstack-usage -I../drivers
LDFLAGS := $(CPU) -T linker.ld -nostdlib -Wl,--gc-sections -Wl,-Map=$(BUILD)/bridge.map

.PHONY: all flash clean
all: $(BUILD)/bridge.bin

$(BUILD)/%.o: src/%.c $(wildcard src/*.h) ../drivers/lsb_frame.h Makefile
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/bridge.elf: $(OBJS) linker.ld
	$(CC) $(LDFLAGS) $(OBJS) -lgcc -o $@
	arm-none-eabi-size $@

$(BUILD)/bridge.bin: $(BUILD)/bridge.elf
	arm-none-eabi-objcopy -O binary $< $@

# Needs the board on USB.
flash: $(BUILD)/bridge.elf
	openocd -f board/st_nucleo_f4.cfg -c "program $< verify reset exit"

clean:
	rm -rf $(BUILD)
