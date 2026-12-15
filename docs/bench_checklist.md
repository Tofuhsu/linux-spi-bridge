# Board steps (done 2026-12-15)

Every wiring step is done with the USB cable out. Send a photo of the wiring before the first power-up.

## Wiring

The same SPI wiring as the FreeRTOS logger (steps S1 to S4 of its checklist). The OLED may stay connected.

| BME280 module | NUCLEO-F446RE | Pin |
| --- | --- | --- |
| VCC | 3V3 (CN6) | |
| GND | GND (CN6) | |
| SCL (SCK) | D3 (CN9) | PB3 |
| SDA (MOSI) | D4 (CN9) | PB5 |
| SDO (MISO) | D5 (CN9) | PB4 |
| CSB (CS) | D10 (CN5) | PB6 |

The sensor must be powered from 3V3, not 5V.

## Steps

1. Plug in USB. Find the port: `ls /dev/cu.usbmodem*`
2. `make -C firmware flash`
3. `cd tests && LSB_PORT=/dev/cu.usbmodemXXXX python3 test_board.py | tee ../docs/hardware/board_run.txt`
4. The script asks for each manual step: USB out and in three times while it reads, then the sensor's SDO wire out and in with USB unplugged. It takes about ten minutes.
5. Expected: every line says `pass` and the last line is `all passed`. The lines with means and standard deviations have no pass mark, so read those: the two drivers' means should differ by less than the standard deviation of one reading. The driver's 32-bit pressure formula alone can account for a few Pa.
6. Optional: logic analyzer on PB3, PB4, PB5 and PB6. One reading is two chip-select pulses, 4 and 13 bytes at 1 MHz.

Record the date, commit, board, sensor module and compiler version with every number.

`LSB_SKIP_MANUAL=1` leaves out step 4. `docs/hardware/board_run1.txt` is the first run with all manual steps; its damaged-frame line is not valid (see the README, "Bugs the tests found"). `board_run2.txt` is the rerun of the automatic part after the fix.

## If it does not work

- `no answer from the bridge` at load: wrong port, another program has the port open, or the image is not flashed. `stty -f /dev/cu.usbmodemXXXX` shows whether the port opens.
- `chip id 0xff`: the sensor does not answer. Check 3V3, CS on D10 and SDO on D5.
- `chip id 0x58`: the module carries a BMP280, which has no humidity sensor. This driver does not support it.
