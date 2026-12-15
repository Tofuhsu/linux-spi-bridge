# linux-spi-bridge

Two Linux kernel drivers that read a BME280 temperature, pressure and humidity sensor through an STM32. Linux runs in QEMU on a Mac, which has no SPI pins. The board supplies them: a small firmware on a NUCLEO-F446RE turns frames on its USB serial port into SPI transfers.

```
Linux 6.18 in QEMU (arm64, own Buildroot image)
  lsb_bme280   IIO driver            /sys/bus/iio/devices/iio:device0/in_temp_input
  lsb_spi      SPI controller        one SPI message = one frame
  PL011 UART
      |  115200 baud, USB
NUCLEO-F446RE
  firmware/    bridge                USART2 interrupt -> frame check -> SPI1
      |  SPI, 1 MHz
BME280
```

**Status (2026-12-15):** the full test suite runs with the firmware on my emulator [cortex-m-emu](https://github.com/Tofuhsu/cortex-m-emu) and its BME280 model. A shorter set of checks passes on the real board and sensor. The board steps are in [docs/bench_checklist.md](docs/bench_checklist.md).

## The parts

- `drivers/lsb_spi.c` binds to a child node of the UART in the device tree (serdev) and registers an SPI controller. Any SPI device driver can use it, within the limits listed at the end.
- `drivers/lsb_bme280.c` is an IIO driver that binds to `bosch,bme280`. Each read starts one forced-mode measurement, waits the datasheet's maximum time and reads status, settings and data in one burst. A missing sensor cannot pass, because the settings must read back as written.
- `drivers/lsb_frame.h` is the frame format, shared by driver and firmware: COBS framing, sequence number, CRC-32. The host repeats a request after damage or 100 ms of silence, five tries in all. The bridge keeps its last reply and repeats it for a repeated sequence number, so a retry never runs an SPI transfer twice.
- `firmware/` is bare-metal C without a HAL, 2.2 KB.
- `linux/` builds the kernel, the modules and the root file system in a container.

## Results on the board

NUCLEO-F446RE with an HW-611 BME280 module, 2026-12-15, bridge firmware from commit `2c69db3`, normal kernel. The raw output is in [docs/hardware](docs/hardware).

| What | Result |
| --- | --- |
| Driver against the firmware's own code, same registers | equal in 100 of 100 samples |
| One reading, first request to last reply | median 20.6 ms, 95 % under 21.9 ms, 200 readings, oversampling x1 |
| Own driver and the kernel's `bmp280` in turns, 100 readings each | means differ by 0.010 °C, 1.9 Pa and 0.005 %RH; one reading varies by 0.03 to 0.04 °C, 1.7 to 1.8 Pa and 0.05 to 0.06 %RH (standard deviation) |
| 2,004 frames with flipped bits | 962 readings good, 47 reported as errors, 0 wrong |
| USB cable pulled while Linux reads, 3 times | error after 0.55 to 0.63 s, reads again after replugging |
| Sensor's data wire pulled | load reports chip id `0xff`; works again with the wire back |

The last two rows come from the first run and the others from the second. In the pressure row the difference of the means is slightly larger than the spread of one reading, which fits the formula difference listed under Limits.

## Results in emulation

Linux 6.18.68, QEMU 11.1.4 with HVF on an Apple silicon Mac, arm-none-eabi-gcc 16.2.0. "Debug" is a kernel with KASAN, lockdep, kmemleak and UBSAN.

| What | Result |
| --- | --- |
| Values against the STM32 firmware's own code, same registers | equal at 40 of 40 sensor settings, and for all 8,533,516 valid results of 20 million random inputs on the host |
| Values against the kernel's `bmp280` driver, same sensor | pressure and humidity equal at 11 of 11 settings, temperature within 0.01 °C |
| Frames with one to eight flipped bits | 10,172 of 40,420 frames (debug: 10,249 of 40,575); none passed the CRC |
| Readings during that | 5,001 correct, 249 reported as errors, 0 wrong (debug: 4,991, 259, 0) |
| Bridge unplugged while Linux reads, 20 times | error after 0.58 s at most, next reading after replugging correct every time (debug: 0.57 s) |
| Sensor missing at load, or pulled out while in use | load reports the chip id, reads return an error, both recover |
| Modules loaded and unloaded 100 times, 50 of them during reads | no kernel warnings, and no leaks with the debug kernel |
| Firmware alone on the emulator | 10 tests pass, every single-bit error in a request is refused |

The 249 and 259 errors are the readings where five tries in a row were damaged.

How far these results reach:

- The emulated UARTs have no baud timing, so the emulator says nothing about speed. One reading puts 78 bytes on the line, which is 6.8 ms at 115200 baud, and the sensor needs up to 9.3 ms to measure.
- The sensor model has simple trimming values, so the comparison with the in-tree driver there does not exercise every term. The 20 million random inputs do.
- The damage test draws its faults from a fixed seed. With the CRC check taken out of the driver, the same test reported a wrong humidity within 15 seconds.
- Three deliberate bugs in `tests/selfcheck` (use after free, lock order, leak) are all reported by the debug kernel, so a clean log means the checkers were on.

## Bugs the tests found

- The BME280 driver put its debug file in the IIO device's debugfs directory. The IIO core only creates that directory for drivers with register access, so the file landed in the debugfs root and would have outlived the module.
- 255 statistics requests in a row brought an old sequence number back, and the bridge would have answered the next transfer with the old reply. Any other request now clears the kept reply.
- The driver first sent again at the first sign of damage. One bad frame often arrives in several pieces, and each piece used up a try, so about 14 % of readings failed with a quarter of the frames damaged. It now waits 15 ms for the line to settle, and 4.7 % fail under the same kind of damage.

- The first board run reported a pass with 0 good readings out of 1,536 in the damaged-frame test, because the script only required that no reading was wrong. The link had died: the board's ST-LINK (firmware V2J33M25, macOS host) stops passing bytes to the chip after a USB write whose length is a multiple of 16. Writing 1 to 130 bytes showed it at all 8 such lengths and at none of the other 122. A chip reset does not help, a USB reset does. `tests/link.py` now adds one zero byte to such writes, which the bridge ignores, and the script requires most readings to succeed. Undamaged BME280 traffic had no such length in these runs.

## Build and run

Needs macOS on Apple silicon, Docker, and from Homebrew `qemu`, `dtc` and `arm-none-eabi-gcc`.

```bash
make fetch       # kernel and Buildroot sources, checksums verified
make linux       # root file system and two kernels, about 15 minutes
make unit        # arithmetic, and the firmware on the emulator
make test        # the whole chain, about 10 minutes
make test-debug  # the same with the debug kernel
```

`tests/lab.py` starts the whole chain from Python:

```python
from lab import Lab
lab = Lab()
lab.load("lsb_spi", "lsb_bme280")
print(lab.read("in_temp_input"))   # milli degrees Celsius
```

With `LSB_PORT=/dev/cu.usbmodem...` the same code talks to the board instead of the emulator.

## Limits

- One chip select, 8-bit words, a fixed 1 MHz clock and 64 bytes per SPI message. The driver refuses a message that asks for more, for a chip-select change or for a delay inside it. The core refuses a device that needs a slower clock.
- A request takes up to 0.5 s to fail when the bridge is gone.
- No interrupt line from the board to Linux, no buffered sampling in the BME280 driver, and no power management.
- Pressure uses the datasheet's 32-bit formula, the same as the firmware it is compared with. Against the 64-bit formula of the in-tree driver it differs by 1.7 Pa on average and 6.6 Pa at most over the valid part of 20 million random inputs. The sensor's own absolute accuracy is ±100 Pa from 0 to 65 °C.
- Below zero the last digit can differ from the in-tree driver by 0.01 °C. The datasheet shifts right, the in-tree driver divides, and the two round negative numbers differently.
- The drivers are out of tree and have not been sent to the kernel lists.

## License

The kernel modules are GPL-2.0.
