# S88Gateway

(deutsche Version weiter unten)

## Description

Firmware for the S88Gateway board (RP2040, platform `MLLS88GWV1`). The gateway reads the S88 feedback bus passively and presents the contacts to the MobaLedLib CPU as buttons. It emulates the "Push Button Action 4017" key matrix board (KEY80).

## Features

- Passive S88 reading (PIO + DMA, no CPU load per bit), optically isolated
- KEY80 output with exact timing (PIO + DMA, started by the reset interrupt of the CPU)
- Short contacts are latched until the CPU has scanned them, so no message is lost although S88 and MobaLedLib run asynchronously
- Number of channels (8 .. 256) set with jumpers on connector X5
- Identity: `~MLLIDENT 1` makes the LED blink yellow-white-blue, `~MLLINFO` returns `~MLLINFO type=S88GATEWAY ver=<version> platform=MLLS88GWV1`
- Status LED (MobaLedLib / FastLED patterns)
- Optional debug output on the serial interface (level 0..3)
- Not implemented yet: cascading (CLKOUT stays LOW)

## Status LED

| Signal | Meaning |
|---|---|
| blue, pink, pink | start after power on |
| red, pause, blue, pause | no S88 signal |
| red, pause, pink, pause | no MobaLedLib signal |
| red, pause, red, pause | no signal at all |
| yellow, white, blue | identity mode |
| off | everything fine |

## Build

```
pio run -e S88Gateway          (build.cmd)
pio run -t upload -e S88Gateway --upload-port COMx   (compile.cmd)
```

The version is set in `platformio.ini` (`-DAPP_VERSION=x.y`). Every build writes `firmware/S88Gateway-Vx.y.uf2`, `.desc` (from `S88Gateway.desc` and `LICENSE.txt`) and `.zip` (uf2 + desc) via `copy_firmware.py`.

After changes of `src/S88Input.pio` regenerate the header: `pioasm.exe -o c-sdk S88Input.pio S88Input.pio.h`.

## Versions

| Version | Change |
|---|---|
| 0.1 | first versioned release: identity, type/version, FastLED status patterns, firmware zip |
| 0.5 | identity has priority over all status signals, identity timeout fix, second LED chain on GPIO5, user-defined LED patterns, latch against lost S88 messages |

---

## Kurzbeschreibung

Firmware für die Platine S88Gateway (RP2040, Plattform `MLLS88GWV1`). Das Gateway liest den S88-Rückmeldebus passiv mit und stellt die Kontakte der MobaLedLib-CPU als Taster zur Verfügung. Es bildet dazu die Tastenplatine "Push Button Action 4017" (KEY80) nach.

## Features

- Passives Lesen des S88-Busses (PIO + DMA, keine CPU-Last pro Bit), galvanisch getrennt
- KEY80-Ausgang mit exaktem Timing (PIO + DMA, gestartet vom Reset-Interrupt der CPU)
- Kurze Meldungen werden gemerkt, bis die CPU sie abgeholt hat. Es geht keine Meldung verloren, obwohl S88 und MobaLedLib asynchron laufen
- Kanalanzahl (8 .. 256) per Jumper am Stecker X5
- Identity: `~MLLIDENT 1` lässt die LED gelb-weiß-blau blinken, `~MLLINFO` liefert `~MLLINFO type=S88GATEWAY ver=<Version> platform=MLLS88GWV1`
- Status-LED (MobaLedLib / FastLED Patterns)
- Optionale Debug-Ausgabe auf der seriellen Schnittstelle (Level 0..3)
- Noch nicht implementiert: Kaskadierung (CLKOUT bleibt LOW)

## Status-LED

| Signal | Bedeutung |
|---|---|
| blau, pink, pink | Start nach dem Einschalten |
| rot, Pause, blau, Pause | kein S88-Signal |
| rot, Pause, pink, Pause | kein MobaLedLib-Signal |
| rot, Pause, rot, Pause | überhaupt kein Signal |
| gelb, weiß, blau | Identity-Modus |
| aus | alles in Ordnung |

## Build und Version

Die Version steht in `platformio.ini` (`-DAPP_VERSION=x.y`). Jeder Build erzeugt in `firmware/` die Dateien `S88Gateway-Vx.y.uf2`, `.desc` (aus `S88Gateway.desc` und `LICENSE.txt`) und `.zip` (uf2 + desc). Das erledigt `copy_firmware.py`.

## License / Lizenz

LGPL-2.1-or-later, see `LICENSE.txt`.
