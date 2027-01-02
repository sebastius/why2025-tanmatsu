# C6 LoRa receive test (WHY2025 badge)

A test program for the ESP32-C6 alone: it sets up the RA-01SH (SX1262) and only **receives**. There is no
transmit code in it, so it is safe without an antenna. It listens on Meshtastic's EU LongFast channel
(869.525 MHz, BW 250 kHz, SF11, CR 4/5, sync word 0x2B) and logs only counts, RSSI and SNR, never the
payload. Works without the DIO1/BUSY wires of the LoRa mod: it waits fixed times instead of BUSY and polls
the IRQ status over SPI.

It replaces the C6 firmware while it runs: flash it through the P4 UART bridge and put the web flasher's
C6 firmware back afterwards.

To read its log, the P4 ran a copy of tools/c6-uart-bridge with `gpio_set_level(C6_BOOT, 1)`, so the C6
boots its own firmware and the bridge passes its UART0 to the side USB-C port at 115200 baud.

First run, 2027-01-02, badge without antenna and without the mod's wires: the chip answers
("SX1261 V2D 2D02", no TCXO needed, no device errors), stays in RX, noise floor about -112 dBm,
no packets in 100 s.
