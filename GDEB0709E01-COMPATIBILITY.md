> **Update 2026-12-05:** superseded in part. The init diff below compared
> against the *13.3"* GDEP133C02 example. Good Display's own GDEB0709E01
> demo differs far more (PSR `DF 6B`, PLL, POFS, `0xA4/0xA5`, boost values,
> DRF/POF data bytes swapped, `0x74`) and is now implemented in
> `firmware/src/gdeb0709/display.cpp` (envs `133c02-7in09`, `ee02-7in09`).
> The demo also sends the buffer untransposed, portrait 1200x1600, master =
> left 300 bytes of each row, slave = right 300. Still untested on hardware.

# Driving a Good Display GDEB0709E01 (7.09") from the Seeed XIAO ePaper EE02

**Status: paper analysis only. Nothing here has been tested on hardware.**
Date: 2026-11-24.

## Summary

The EE02 board (built for the 13.3" Seeed T133A01 Spectra 6 panel) should be
able to drive Good Display's 7.09" Spectra 6 panel, GDEB0709E01. The FPC
pinout, interface, supply rails and resolution all match. The open items are
four init register values, the panel's gold-finger fit, and whether the 7.09"
keeps the master/slave row split.

Rough confidence: about 90% that it works at the connector/electrical level,
about 75% that it works well with only init-value tuning.

## Panels compared

| | Seeed T133A01 (13.3", current target) | Good Display GDEB0709E01 (7.09") |
|---|---|---|
| Type | Spectra 6, 6 colors | Spectra 6, 6 colors |
| Resolution | 1200 x 1600 | 1200 x 1600 |
| Active area | about 13.3" diagonal | 108 x 144 mm, 282 PPI, 90 um pitch |
| FPC | 60-pin, 0.5 mm | 60-pin, 0.5 mm golden finger |
| Interface | 3-wire / 4-wire / quad SPI (BS0/BS1) | same |
| Chip selects | CSB_M + CSB_S | CSB_M + CSB_S |
| VGH | 26 / 27 / 28 V | 26 / 27 / 28 V |
| VGL | -21 / -20 / -19 V | -21 / -20 / -19 V |
| VDD / VDDIO | 2.4 - 3.6 V | 2.4 - 3.6 V |
| AVDD | 2.4 - 6.0 V | 2.3 - 6.0 V |
| VCC (LDO) | 1.2 / 1.3 / 1.4 V | 1.3 / 1.35 / 1.4 V |
| Source voltages (VSPH, VSNH, ...) | set by driver registers | set by driver registers |
| VCOM | set in the chip | set in the chip |

Because the pixel grid and 3:4 shape are identical, the 960,000-byte 4bpp
buffer and the worker image pipeline should not need to change.

## Pinout check

Pins 1-60 of the EE02's J1, Good Display's reference board (FPC-05FB-60PH20),
the 13.3" datasheet, and the GDEB0709E01 datasheet all use the same signal
names in the same order, for example:

- 1 VCOMBD_M ... 8 GND, 9 AVDD, 10 VDD, 12 VCC, 13/14 VDDP, 16/17 VDDN,
  18 VCC1, 19 VDDIO
- 22/23 BS0/BS1, 24 RST_N, 25 BUSY_N, 26 DC/X, 27 CSB_M, 28 SCL,
  29-32 SI0-SI3
- 36 VCOMBD_S ... 42-53 source-voltage pins, 54 FPL_VCOM, 55 TFT_VCOM,
  56 VBB_3P5V, 58 CSB_S, 59 VGH, 60 VGL

Pins 36-60 of the GDEB0709E01 were confirmed from extracted datasheet text, not
a clear image. Reference-board notes: pins 11 (TFT_RELAY), 15 (VPP) and
57 (TFTVCOM_SENSE) look unconnected there, while the EE02 connects VPP and
TFTVCOM_SENSE to board nets. That should be harmless if the 7.09" FPC leaves
them open. The reference board ties the `...I` source pins (45-47, 51-53) to
their outputs. The EE02 looks to do the same, but this was not verified.

EE02 control signals (from `firmware/src/ee02/config.h`): CS master GPIO44,
CS slave GPIO41, CLK GPIO7, MOSI GPIO9, DC GPIO10, reset GPIO38, busy GPIO4,
power GPIO43.

Note: the Good Display example code and driver board use different ESP32 pins
(CS 18/17, RST 6, DC 2, BUSY 7, SCK 9, MOSI 41). That does not matter for the
EE02, whose wiring is fixed.

## Init sequence diff

Compared `firmware/src/ee02/display.cpp` (Seeed T133A01 values) against Good
Display's GDEP133C02 ESP32 example (`GDEP133C02.c`). Four values differ:

| Command | EE02 firmware (current) | Good Display example |
|---|---|---|
| `0x74` analog test mode (master only) | `C0 1C 1C CC CC CC 15 15 55` | `C0 1E 1E CE CE CE 15 15 55` |
| `0x50` CDI | `37` | `F7` |
| `0x06` BTST_P | `D8 18` | `E8 28` |
| `0x05` BTST_N | `D8 18` | `E8 28` |

Identical in both: `0xF0` (`49 55 13 5D 05 10`), PSR `DF 69`, TCON `03 03`,
`0x86` `10`, PWS `22`, CCSET `01`, TRES `04B0 0320` (1200 / 800 per chip), PWR
`0F 00 28 2C 28 38`, `0xB6` `07`, `0xB7` `01`, `0xB0` `01`, `0xB1` `02`, DRF
`01`, POF `00`, and the palette (`00/11/22/33/55/66`).

Minor differences:
- Good Display sends CCSET (`0xE0`) during init; the EE02 firmware sends it at
  the start of `transferData()`.
- Good Display sends each row's left/right halves to master/slave; the EE02
  firmware transposes the buffer so master gets rows 0-599 and slave 600-1199.
  Both fill two 600-wide halves.
- The refresh sequence (PON, wait busy, 30 ms, DRF, wait, POF, wait) matches.

The two 13.3" sources differ from each other on those four values, so they
look like per-panel tuning. Neither is guaranteed for the 7.09". The datasheet
lists no command table or init values for it.

## Risks and open items

1. **No init values for the 7.09".** Wrong values most likely give washed-out
   colors or ghosting rather than damage. Ask Good Display for a
   GDEB0709E01-specific example or init sequence.
2. **Master/slave split unconfirmed.** The 7.09" has a CSB_S pin like the
   13.3", but it is not confirmed that both chips are used with a 600/600 row
   split, as the current firmware assumes.
3. **FPC fit.** Gold-finger side, thickness, length and orientation are only in
   the datasheet drawings. The EE02 ships with a 60-pin adapter and FFC
   extension cable that may help. Dry-fit before powering.
4. **Pixel density.** 282 PPI on a 108 x 144 mm panel vs the much larger 13.3"
   means finer pixels. Dither and tone settings in the worker pipeline may
   want a second look.
5. **No runtime panel detection.** Supporting both panels would need a build
   flag or a second PlatformIO environment.
6. **Minor doc inaccuracy.** `CLAUDE.md` calls the controllers "UC8179", but the
   commands in use (`0x74`, `0xF0`, `0xB0`, ...) are not UC8179's. They belong
   to the T133A01-family controller.

## Suggested bring-up plan

1. Dry-fit the 7.09" FPC to the EE02 connector (with the adapter / FFC cable if
   needed).
2. Make the four init values above selectable at compile time, defaulting to
   the current Seeed values (a `PANEL_7IN09` flag or a second PlatformIO
   environment).
3. Flash and run a full-white refresh, then a color bar. Check that both halves
   of the panel update and the split is correct.
4. If colors or contrast look wrong, switch to the Good Display values and
   compare.
5. If neither set is right, ask Good Display for the GDEB0709E01 values.
6. Once it works, retune the dither / tone settings for the smaller panel.

## Sources

- `GDEB0709E01.pdf` (Good Display datasheet, rev 1.0, 2026-03-20)
- `13_3_E6_eInk_Display_module_Datasheet.pdf` (Seeed T133A01, 13.3")
- `202000224_XIAO_ePaper_Display_Board_EE02_V1.pdf` (EE02 schematic, 2025-11-13)
- `EN-ESP32-133C02-IL.pdf` (Good Display ESP32-133C02-IL driver board manual)
- Good Display `GDEP133C02` ESP32 example code (`GDEP133C02.c`, `pindefine.h`)
- Good Display reference-board control-signal schematic (screenshot)
- This repo: `firmware/src/ee02/display.cpp`, `firmware/src/ee02/config.h`
- Good Display product page: https://www.good-display.com/product/1018.html
- Seeed EE02 product page:
  https://www.seeedstudio.com/XIAO-ePaper-Display-Board-ESP32-S3-EE02-p-6639.html
