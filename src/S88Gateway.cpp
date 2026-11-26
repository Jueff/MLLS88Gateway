// SPDX-FileCopyrightText: 2025-2026 Juergen Winkler <MobaLedLib@gmx.at>
// SPDX-License-Identifier: LGPL-2.1-or-later
// S88Gateway: liest den S88-Bus passiv mit und stellt die Kontakte als KEY80-Tasten (4017-Matrix) bereit.
//
// Hardware: Platine S88Gateway V1.0/V1.1 (RP2040)
//
// Ablauf ohne CPU-Last pro Bit:
//   S88-Eingang : PIO tastet pro Clock 1 Bit ab -> DMA sammelt die Bits in einen RAM-Puffer
//                 -> Load-Interrupt schließt den Frame ab und startet PIO/DMA neu
//   KEY-Ausgang : Reset-Interrupt (CPU beginnt neuen Tastenscan) lädt die Bits per DMA in den PIO-TX-FIFO
//                 -> PIO gibt die Bits im Takt der CPU-Clock-Flanken aus
#include <Arduino.h>
#include "MobaLedLib.h"          // bringt FastLED mit
#include "hardware/pio.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/clocks.h"
#include "hardware/timer.h"
#include "S88Input.pio.h" // Erzeugt mit pioasm aus S88Input.pio

// --- Version, Typ und Identifikation (~MLLINFO, ~MLLIDENT) ---
// APP_VERSION kommt aus platformio.ini (build_flags), copy_firmware.py benutzt sie fuer die Dateinamen.
#ifndef STRINGIFY2
#define STRINGIFY2(x) #x
#define STRINGIFY(x) STRINGIFY2(x)
#endif
#ifndef APP_VERSION
#define APP_VERSION 0.0
#endif
#define MLL_FW_TYPE "S88GATEWAY"
#define MLL_FW_PLATFORM "MLLS88GWV1"   // muss mit "platform" in S88Gateway.desc uebereinstimmen
#include "MLLAdminCommunication.h"

// --- Pin Definitionen (Platine V1.0 / V1.1) ---
// S88 (über Optokoppler HCPL-2631)
const int PIN_S88_DATA      = 11;
const int PIN_S88_CLOCK     = 12;   // muss direkt auf DATA folgen (PIO: Pin 1 relativ zur IN-Basis)
const int PIN_S88_LOAD      = 13;
const int PIN_S88_RESET     = 14;   // noch nicht benutzt
// KEYBRD-Anschluss (5V-Signale, Eingänge über Spannungsteiler 10k/15k)
const int PIN_KEY_RESET     = 0;    // Eingang
const int PIN_KEY_CLKIN     = 1;    // Eingang
const int PIN_KEY_CLKOUT    = 2;    // Ausgang zum nächsten Modul (Kaskade noch nicht implementiert -> LOW)
const int PIN_KEY_DATA      = 3;    // Ausgang (Puffer 74HCT125 + Diode -> BUTTON)
const int PIN_KEY_OE        = 4;    // Ausgang, Enable des Datenpuffers, LOW = aktiv
const int PIN_NEOPIXEL      = 16;   // WS2812 auf dem RP2040-Modul
const int PIN_LED_EXT       = 5;    // zwei WS2812 (LED1, LED2)

// Die HCPL-2631 sind (laut 6N137-Familie) invertierend: S88-Signal HIGH -> GPIO LOW.
// 1 = Platine mit Optokopplern, 0 = Testaufbau ohne Optokoppler
#define S88_INPUTS_INVERTED 1

// --- Debug-Ausgaben auf der seriellen Schnittstelle ---
//   0 = aus
//   1 = Start-Info und Status alle 5 s (Zähler, Zeiten, Warnungen)
//   2 = zusätzlich S88-Frames, wenn sich der Inhalt ändert
//   3 = zusätzlich jeder S88-Frame und jeder KEY-Reset
// Zur Laufzeit umschaltbar: Zeichen '0'..'3' senden. 'i' = Start-Info erneut, '?' = Hilfe.
#define DEBUG_LEVEL_DEFAULT 0   // im Serienbetrieb aus (die serielle Schnittstelle gehoert den ~MLL-Kommandos)

const int MAX_BITS  = 256;              // max. Anzahl S88-Kontakte = KEY-Kanäle
const int KEY_WORDS = MAX_BITS / 32;    // 8 Worte = Tiefe des TX-FIFO (JOIN_TX)

// --- Konfiguration per Jumper am Stecker X5 (OPTIONS) ---
// Jumper zwischen einem ungeraden Pin (GND) und dem zugehörigen geraden Pin = Bit gesetzt.
// Wert 0..31 -> Anzahl S88-Bytes = Wert + 1 -> 8, 16, ... 256 KEY-Kanäle.
// Die Zuordnung (X5 Pin 2, 4, 6, 8, 10 -> GP29, 28, 27, 26, 15) ist aus dem Schaltplan abgelesen: bitte prüfen.
const int OPTION_PINS[5] = { 29, 28, 27, 26, 15 };   // Bit 0 ... Bit 4
const int OPTION_PIN_COUNT = 5;

// --- Statusanzeige: eine WS2812 (GP16) ueber MobaLedLib/FastLED, Muster als Pattern ---
// Jedes Muster hat 3 Kanaele (R, G, B) mit 1 Bit je Kanal. Ein Schritt = 3 Bits, Bits LSB zuerst.
//   Startsignal       : blau  pink  pink                       (einmal, beim Einschalten)
//   kein S88-Signal   : LED1 rot, LED2 blau im Wechsel
//   kein MLL-Signal   : LED1 rot, LED2 pink im Wechsel
//   gar kein Signal   : LED1 rot, LED2 rot im Wechsel
//   Identifikation    : gelb weiss blau                        (~MLLIDENT 1; waehrenddessen kein anderes Signal)
// Die Pattern in MobaLedLib_Configuration() sind vom Autor festgelegt und werden nicht ohne Auftrag geaendert.
//   alles in Ordnung  : LED aus
// "pink" ist hier Rot+Blau (Magenta), mehr gibt ein Bit je Kanal nicht her.
const int      NUM_LEDS         = 3;        // LED auf dem Modul (GP16) + LED1 und LED2 an GP5; 
const uint8_t  HB_INPUT         = 0;        // erster MobaLedLib-Eingangskanal
const uint8_t  MAX_BRIGHT       = 20;
const uint32_t STEP_MS          = 300;      // Dauer eines Schrittes der Fehlermuster
const uint32_t STARTUP_SIGNAL_DURATION = 6 * STEP_MS + 100;   // Startsignal genau einmal zeigen
const uint32_t STARTUP_PAUSE    = 1500;     // danach LED aus, bevor ein Fehlermuster beginnen darf
const uint32_t S88_TIMEOUT_US   = 2000000;  // keine S88-Frames seit 2 s -> "kein S88-Signal"
const uint32_t KEY_TIMEOUT_US   = 1000000;  // keine CPU-Resets seit 1 s -> "kein MLL-Signal" (CPU scannt alle 100 ms)

enum Signal : uint8_t {
    SIG_STARTUP   = 0,
    SIG_NO_S88    = 1,
    SIG_NO_MLL    = 2,
    SIG_NO_SIGNAL = 3,
    SIG_IDENTITY  = 4,
    SIG_MAX       = SIG_IDENTITY,
    SIG_OFF       = 0xFF
};

CRGB leds[NUM_LEDS];

MobaLedLib_Configuration()
{
    // NStru: 0 = 24 Bit (8 Schritte), 128 = 12 Bit (4 Schritte), 224 = 9 Bit (3 Schritte); je 1 Bit pro Kanal, Startkanal 0
    // Das Startmuster ist laenger (2400 ms) als seine Anzeigezeit (1900 ms), damit es nicht von vorn beginnt (blaues Flackern)
    // Startsignal: gleichzeitig auf LED1 und LED2 (blau, aus, pink, aus, pink, aus, aus, aus)
    PatternT1(0,  64, HB_INPUT + SIG_STARTUP,   3, 0, MAX_BRIGHT, 0, PM_NORMAL, 500, 44,  1)
    // Fehlerzustaende (Patterns vom Autor, 6 Kanaele = LED1 und LED2, 2 Schritte je 500 ms, sofort wieder von vorn)
    // kein S88-Signal: LED1 rot, LED2 blau im Wechsel
    PatternT1(0, 128, HB_INPUT + SIG_NO_S88,    3, 0, MAX_BRIGHT, 0, PM_NORMAL, 500,  1,  1)
    // kein MLL-Signal: LED1 rot, LED2 pink im Wechsel
    PatternT1(0, 128, HB_INPUT + SIG_NO_MLL,    3, 0, MAX_BRIGHT, 0, PM_NORMAL, 500, 65,  1)
    // gar kein Signal: LED1 rot, LED2 rot im Wechsel
    PatternT1(0, 128, HB_INPUT + SIG_NO_SIGNAL, 3, 0, MAX_BRIGHT, 0, PM_NORMAL, 500, 65,  0)
    // Identifikation: gelb, weiss, blau (hat Vorrang vor allen anderen Signalen)
    PatternT1(0, 224, HB_INPUT + SIG_IDENTITY,  3, 0, MAX_BRIGHT, 0, PM_NORMAL, 500, 59,  1)
  
    // LED1 und LED2 an GPIO5
    PatternT1(1,   0, HB_INPUT + SIG_STARTUP,   6, 0, MAX_BRIGHT, 0, PM_NORMAL, 500,  4, 74, 0, 0)
    // Fehlerzustaende (Patterns vom Autor, 6 Kanaele = LED1 und LED2, 2 Schritte je 500 ms, sofort wieder von vorn)
    // kein S88-Signal: LED1 rot, LED2 blau im Wechsel
    PatternT1(1, 128, HB_INPUT + SIG_NO_S88,    6, 0, MAX_BRIGHT, 0, PM_NORMAL, 500,  1,  8)
    // kein MLL-Signal: LED1 rot, LED2 pink im Wechsel
    PatternT1(1, 128, HB_INPUT + SIG_NO_MLL,    6, 0, MAX_BRIGHT, 0, PM_NORMAL, 500,  1, 10)
    // gar kein Signal: LED1 rot, LED2 rot im Wechsel
    PatternT1(1, 128, HB_INPUT + SIG_NO_SIGNAL, 6, 0, MAX_BRIGHT, 0, PM_NORMAL, 500,  1,  2)
    // Identifikation: gelb, weiss, blau (hat Vorrang vor allen anderen Signalen)
    PatternT1(1, 128, HB_INPUT + SIG_IDENTITY,  6, 0, MAX_BRIGHT, 0, PM_NORMAL, 500,  3, 78, 96, 7, 8)

    EndCfg // End of the configuration
};
MobaLedLib_Create(leds);   // MobaLedLib-Instanz

static uint8_t lastSignal = SIG_OFF - 1;   // erzwingt beim ersten Aufruf eine Umschaltung

static void setSignal(uint8_t signal)
{
    if (signal == lastSignal) return;
    for (uint8_t i = 0; i <= SIG_MAX; i++) MobaLedLib.Set_Input(HB_INPUT + i, 0);
    MobaLedLib.Update();                                   // alte LED-Werte loeschen, bevor das neue Muster startet
    lastSignal = signal;
    if (signal <= SIG_MAX) MobaLedLib.Set_Input(HB_INPUT + signal, 1);
}

// --- PIO / DMA Ressourcen ---
static PIO  pioS88 = pio0;
static PIO  pioKey = pio1;
static int  smS88  = -1;
static int  smKey  = -1;
static uint offsetS88 = 0;
static uint offsetKey = 0;
static int  dmaS88 = -1;
static int  dmaKey = -1;

// --- Puffer ---
// Alle GPIO-Interrupts laufen im selben IRQ-Handler und unterbrechen sich daher nicht gegenseitig.
static uint32_t s88Raw[2][MAX_BITS];            // 1 Wort pro Bit (Bit 0 = Datenbit), Doppelpuffer
static volatile uint8_t s88RawCur = 0;
static uint32_t s88Packed[KEY_WORDS];           // letzter kompletter Frame, LSB zuerst (Bit i = Wort i/32, Bit i%32)
static uint32_t s88Pending[KEY_WORDS];          // ODER aller Frames seit dem letzten KEY-Scan (damit kurze Meldungen nicht verloren gehen)
static volatile uint32_t s88ShortFrames = 0;    // verworfene, zu kurze Frames
static uint32_t keyWords[KEY_WORDS];            // Quelle für die DMA zum KEY-Ausgang

static uint16_t keyChannels = 8;                // Anzahl KEY-Kanäle laut Jumper (wird in setupOptions() gesetzt)
static uint8_t  optionValue = 0;                // Rohwert der Jumper
static uint32_t keyMask[KEY_WORDS];             // Bits >= keyChannels werden immer als 0 gesendet

static volatile uint16_t s88BitCount = 0;
static volatile bool     s88Overflow = false;
static volatile bool     s88DataReady = false;
static volatile uint32_t s88Frames = 0;
static volatile uint32_t keyResets = 0;

// --- Diagnose (nur Messwerte, keine Funktion) ---
static volatile uint32_t dbgS88LastLoadUs = 0;      // Zeitpunkt des letzten Load-Interrupts
static volatile uint32_t dbgS88PeriodUs = 0;        // Zeit zwischen den letzten beiden Frames
static volatile uint32_t dbgS88PeriodMin = 0xFFFFFFFF, dbgS88PeriodMax = 0;
static volatile uint32_t dbgS88IsrMaxUs = 0;        // längste Laufzeit des Load-Interrupts
static volatile uint32_t dbgKeyLastResetUs = 0;
static volatile uint32_t dbgKeyPeriodUs = 0;        // Zeit zwischen den letzten beiden Resets = ein kompletter Tastenscan
static volatile uint32_t dbgKeyPeriodMin = 0xFFFFFFFF, dbgKeyPeriodMax = 0;
static volatile uint32_t dbgKeyIsrMaxUs = 0;        // längste Laufzeit des Reset-Interrupts
static volatile uint8_t  dbgKeyTxLevel = 0;         // TX-FIFO-Rest beim letzten Reset (Worte, die die CPU nicht abgeholt hat)
static volatile uint8_t  dbgDmaKeyBusy = 0;         // DMA zum KEY-Ausgang war beim Reset noch aktiv (sollte nie vorkommen)

// --- ISRs ---

// S88 Load: Ende des laufenden Frames. Frame abschließen und PIO/DMA sofort neu starten.
void __not_in_flash_func(handleS88Load)() {
    uint32_t t0 = time_us_32();
    if (dbgS88LastLoadUs != 0) {
        uint32_t p = t0 - dbgS88LastLoadUs;
        dbgS88PeriodUs = p;
        if (p < dbgS88PeriodMin) dbgS88PeriodMin = p;
        if (p > dbgS88PeriodMax) dbgS88PeriodMax = p;
    }
    dbgS88LastLoadUs = t0;

    // Laufende DMA stoppen, Anzahl der bisher übertragenen Bits aus der Schreibadresse bestimmen
    dma_channel_abort(dmaS88);
    uint32_t *base = s88Raw[s88RawCur];
    uint32_t n = ((uint32_t)dma_channel_hw_addr(dmaS88)->write_addr - (uint32_t)base) / sizeof(uint32_t);
    // Reste, die noch im FIFO liegen, einsammeln
    while (!pio_sm_is_rx_fifo_empty(pioS88, smS88) && n < MAX_BITS) {
        base[n++] = pio_sm_get(pioS88, smS88);
    }

    // Sofort neu starten (der nächste Frame beginnt gleich), danach in Ruhe auswerten
    uint8_t finished = s88RawCur;
    s88RawCur ^= 1;
    pio_sm_set_enabled(pioS88, smS88, false);
    pio_sm_clear_fifos(pioS88, smS88);
    pio_sm_restart(pioS88, smS88);
    pio_sm_exec(pioS88, smS88, pio_encode_jmp(offsetS88));
    dma_channel_set_write_addr(dmaS88, s88Raw[s88RawCur], false);
    dma_channel_set_trans_count(dmaS88, MAX_BITS, true);
    pio_sm_set_enabled(pioS88, smS88, true);

    // Bits packen
    uint32_t packed[KEY_WORDS] = {0};
    const uint32_t *src = s88Raw[finished];
    for (uint32_t i = 0; i < n; i++) {
        if (src[i] & 1) packed[i >> 5] |= 1UL << (i & 31);
    }
    s88BitCount = n;
    s88Overflow = (n >= MAX_BITS);
    s88Frames = s88Frames + 1;
    if (n < keyChannels) {
        // Unvollstaendiger Frame (z.B. der erste nach dem Start): nicht uebernehmen, sonst entstehen Scheinmeldungen
        s88ShortFrames = s88ShortFrames + 1;
    } else {
        for (int i = 0; i < KEY_WORDS; i++) {
            s88Packed[i]  = packed[i];
            s88Pending[i] |= packed[i];     // Meldung merken, bis die CPU sie abgeholt hat
        }
        s88DataReady = true;
    }

    uint32_t dur = time_us_32() - t0;
    if (dur > dbgS88IsrMaxUs) dbgS88IsrMaxUs = dur;
}

// KEY Reset: die CPU beginnt einen neuen Tastenscan. Spätestens ein Tick (100ms / Kanäle) später liest sie Kanal 0.
// -> Ausgabe neu synchronisieren und den aktuellen S88-Stand laden.
void __not_in_flash_func(handleKeyReset)() {
    uint32_t t0 = time_us_32();
    if (dbgKeyLastResetUs != 0) {
        uint32_t p = t0 - dbgKeyLastResetUs;
        dbgKeyPeriodUs = p;
        if (p < dbgKeyPeriodMin) dbgKeyPeriodMin = p;
        if (p > dbgKeyPeriodMax) dbgKeyPeriodMax = p;
    }
    dbgKeyLastResetUs = t0;
    // Wieviele Worte hat die CPU im letzten Zyklus aus dem TX-FIFO "verbraucht"? (Autopull holt je 32 Bit)
    dbgKeyTxLevel = pio_sm_get_tx_fifo_level(pioKey, smKey);
    dbgDmaKeyBusy = dma_channel_is_busy(dmaKey) ? 1 : 0;

    pio_sm_set_enabled(pioKey, smKey, false);
    dma_channel_abort(dmaKey);
    pio_sm_clear_fifos(pioKey, smKey);
    pio_sm_restart(pioKey, smKey);
    pio_sm_exec(pioKey, smKey, pio_encode_jmp(offsetKey));

    // Aktueller Stand + alles, was seit dem letzten Scan kurz aktiv war (Latch), danach Latch loeschen
    for (int i = 0; i < KEY_WORDS; i++) {
        keyWords[i] = (s88Packed[i] | s88Pending[i]) & keyMask[i];
        s88Pending[i] = 0;
    }

    dma_channel_set_read_addr(dmaKey, keyWords, false);
    dma_channel_set_trans_count(dmaKey, KEY_WORDS, true);   // füllt den TX-FIFO (8 Worte)
    pio_sm_set_enabled(pioKey, smKey, true);
    keyResets = keyResets + 1;

    uint32_t dur = time_us_32() - t0;
    if (dur > dbgKeyIsrMaxUs) dbgKeyIsrMaxUs = dur;
}

// --- Setup ---

// Jumper am Stecker X5 einlesen (einmalig beim Start). Gesteckter Jumper zieht den Pin auf GND = Bit gesetzt.
static void setupOptions() {
    optionValue = 0;
    for (int b = 0; b < OPTION_PIN_COUNT; b++) {
        pinMode(OPTION_PINS[b], INPUT_PULLUP);
    }
    delay(5);   // Pull-ups einschwingen lassen
    for (int b = 0; b < OPTION_PIN_COUNT; b++) {
        if (digitalRead(OPTION_PINS[b]) == LOW) optionValue |= (1 << b);
    }
    keyChannels = (optionValue + 1) * 8;

    for (int i = 0; i < KEY_WORDS; i++) {
        int rem = (int)keyChannels - i * 32;
        keyMask[i] = (rem >= 32) ? 0xFFFFFFFFUL : (rem > 0 ? ((1UL << rem) - 1) : 0UL);
    }
}

static void setupS88Input() {
    smS88 = pio_claim_unused_sm(pioS88, true);
    offsetS88 = pio_add_program(pioS88, &s88_input_program);

    pio_sm_config c = s88_input_program_get_default_config(offsetS88);
    sm_config_set_in_pins(&c, PIN_S88_DATA);
    sm_config_set_in_shift(&c, false, true, 1);          // 1 Bit pro Wort (Bit 0), Autopush nach jedem Bit
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
    sm_config_set_clkdiv(&c, (float)clock_get_hz(clk_sys) / 2000000.0f);   // 2 MHz

    pio_gpio_init(pioS88, PIN_S88_DATA);
    pio_gpio_init(pioS88, PIN_S88_CLOCK);
    pio_sm_set_consecutive_pindirs(pioS88, smS88, PIN_S88_DATA, 2, false);
#if S88_INPUTS_INVERTED
    // Optokoppler invertieren -> für die PIO wieder zurückdrehen
    gpio_set_inover(PIN_S88_DATA,  GPIO_OVERRIDE_INVERT);
    gpio_set_inover(PIN_S88_CLOCK, GPIO_OVERRIDE_INVERT);
#endif
    pio_sm_init(pioS88, smS88, offsetS88, &c);

    // DMA: RX-FIFO -> s88Raw[]
    dmaS88 = dma_claim_unused_channel(true);
    dma_channel_config d = dma_channel_get_default_config(dmaS88);
    channel_config_set_transfer_data_size(&d, DMA_SIZE_32);
    channel_config_set_read_increment(&d, false);
    channel_config_set_write_increment(&d, true);
    channel_config_set_dreq(&d, pio_get_dreq(pioS88, smS88, false));
    dma_channel_configure(dmaS88, &d, s88Raw[s88RawCur], &pioS88->rxf[smS88], MAX_BITS, true);

    pio_sm_set_enabled(pioS88, smS88, true);

    // Load wird nur von der CPU ausgewertet (kein inover): mit Optokoppler ist es am Pin invertiert
    pinMode(PIN_S88_LOAD, INPUT);
    attachInterrupt(digitalPinToInterrupt(PIN_S88_LOAD), handleS88Load, S88_INPUTS_INVERTED ? FALLING : RISING);
}

static void setupKeyOutput() {
    // Datenpuffer 74HCT125 aktivieren (OE# = LOW). CLKOUT bleibt vorerst LOW (keine Kaskade)
    pinMode(PIN_KEY_OE, OUTPUT);
    digitalWrite(PIN_KEY_OE, LOW);
    pinMode(PIN_KEY_CLKOUT, OUTPUT);
    digitalWrite(PIN_KEY_CLKOUT, LOW);

    smKey = pio_claim_unused_sm(pioKey, true);
    offsetKey = pio_add_program(pioKey, &key_output_program);

    pio_sm_config c = key_output_program_get_default_config(offsetKey);
    sm_config_set_out_pins(&c, PIN_KEY_DATA, 1);
    sm_config_set_in_pins(&c, PIN_KEY_CLKIN);
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);       // 8 Worte = 256 Bit
    sm_config_set_out_shift(&c, true, true, 32);         // LSB zuerst, Autopull nach 32 Bit
    sm_config_set_clkdiv(&c, 1.0f);

    pio_gpio_init(pioKey, PIN_KEY_DATA);
    pio_gpio_init(pioKey, PIN_KEY_CLKIN);
    pio_sm_set_consecutive_pindirs(pioKey, smKey, PIN_KEY_DATA, 1, true);    // Daten: Ausgang
    pio_sm_set_consecutive_pindirs(pioKey, smKey, PIN_KEY_CLKIN, 1, false);  // Clock: Eingang
    pio_sm_init(pioKey, smKey, offsetKey, &c);

    // DMA: keyWords[] -> TX-FIFO (wird im Reset-Interrupt gestartet)
    dmaKey = dma_claim_unused_channel(true);
    dma_channel_config d = dma_channel_get_default_config(dmaKey);
    channel_config_set_transfer_data_size(&d, DMA_SIZE_32);
    channel_config_set_read_increment(&d, true);
    channel_config_set_write_increment(&d, false);
    channel_config_set_dreq(&d, pio_get_dreq(pioKey, smKey, true));
    dma_channel_configure(dmaKey, &d, &pioKey->txf[smKey], keyWords, KEY_WORDS, false);

    // SM bleibt aus, bis der erste Reset der CPU kommt
    pinMode(PIN_KEY_RESET, INPUT);
    attachInterrupt(digitalPinToInterrupt(PIN_KEY_RESET), handleKeyReset, RISING);
}

static uint32_t startupSignalEnd = 0;   // Ende des Startsignals (millis)

void setup()
{
    Serial.begin(115200);

    // Erst FastLED starten (belegt selbst PIO/DMA), dann freie State-Machines belegen (pio_claim_unused_sm)
    FastLED.addLeds<NEOPIXEL, PIN_NEOPIXEL>(leds, 1);          // LED auf dem Modul zeigt LED1
    FastLED.addLeds<NEOPIXEL, PIN_LED_EXT>(leds+1, 2);         // zwei LEDs an GP5: LED1 und LED2
    FastLED.setDither(DISABLE_DITHER);       // keine leicht veraenderten Helligkeitswerte senden
    setSignal(SIG_STARTUP);
    startupSignalEnd = millis() + STARTUP_SIGNAL_DURATION + STARTUP_PAUSE;

    setupOptions();
    setupS88Input();
    setupKeyOutput();
}

// --- Debug-Ausgaben ---

static int debugLevel = DEBUG_LEVEL_DEFAULT;

static void printInfo() {
    Serial.println();
    Serial.println("=== S88Gateway V" STRINGIFY(APP_VERSION) " (Typ " MLL_FW_TYPE ") ===");
    Serial.printf("Build: %s %s, clk_sys %lu MHz, Debug-Level %d\n", __DATE__, __TIME__,
                  (unsigned long)(clock_get_hz(clk_sys) / 1000000UL), debugLevel);
    Serial.printf("Jumper X5: Wert %u -> %u KEY-Kanaele (%u S88-Bytes)\n", optionValue, keyChannels, keyChannels / 8);
    Serial.printf("S88-Eingang: Data GP%d, Clock GP%d, Load GP%d (Reset GP%d ungenutzt), Eingaenge %s\n",
                  PIN_S88_DATA, PIN_S88_CLOCK, PIN_S88_LOAD, PIN_S88_RESET,
                  S88_INPUTS_INVERTED ? "invertiert (Optokoppler)" : "direkt");
    Serial.printf("  PIO%d SM%d Offset %u, DMA-Kanal %d, Load-Interrupt auf %s\n",
                  pio_get_index(pioS88), smS88, offsetS88, dmaS88, S88_INPUTS_INVERTED ? "FALLING" : "RISING");
    Serial.printf("KEY-Ausgang: Reset GP%d, CLKIN GP%d, CLKOUT GP%d (LOW), Data GP%d, OE GP%d (LOW)\n",
                  PIN_KEY_RESET, PIN_KEY_CLKIN, PIN_KEY_CLKOUT, PIN_KEY_DATA, PIN_KEY_OE);
    Serial.printf("  PIO%d SM%d Offset %u, DMA-Kanal %d, Reset-Interrupt auf RISING\n",
                  pio_get_index(pioKey), smKey, offsetKey, dmaKey);
    Serial.println("Befehle: 0..3 = Debug-Level, i = Info, ? = Hilfe");
}

static void printHelp() {
    Serial.println("Debug-Level: 0 = aus, 1 = Status alle 5 s, 2 = + S88-Frames bei Aenderung, 3 = + jeder S88-Frame/KEY-Reset");
    Serial.println("Befehle: 0..3 = Level setzen, i = Info, ? = Hilfe");
}

static void handleSerialCommands() {
    while (Serial.available()) {
        int ch = Serial.read();
        if (ch == '~') MllAdminReceive((char)ch);   // ~MLLINFO / ~MLLIDENT
        else if (ch >= '0' && ch <= '3') {
            debugLevel = ch - '0';
            Serial.printf("> Debug-Level %d\n", debugLevel);
        }
        else if (ch == 'i') printInfo();
        else if (ch == '?') printHelp();
    }
}

static void printBits(const uint32_t *words, int bits) {
    for (int i = 0; i < bits; i++) {
        Serial.print((words[i >> 5] >> (i & 31)) & 1 ? "1" : "0");
        if ((i + 1) % 8 == 0) Serial.print(" ");
    }
}

// --- Loop: nur Anzeige ---

void loop()
{
    static unsigned long lastStatus = 0;
    static unsigned long lastKeyPrint = 0;
    static uint32_t lastFrames = 0, lastResets = 0, lastKeyPrinted = 0;
    static uint16_t lastBits = 0;
    static uint32_t prevSnap[KEY_WORDS];
    static uint16_t prevBits = 0xFFFF;
    static bool infoShown = false;
    unsigned long now = millis();

    handleSerialCommands();

    // Start-Info etwas verzögert, damit ein später geöffneter Serial-Monitor sie noch sieht
    if (!infoShown && now >= 1500) {
        infoShown = true;
        if (debugLevel >= 1) printInfo();
    }

    // S88-Frame
    if (s88DataReady) {
        uint32_t snap[KEY_WORDS];
        uint16_t bits;
        bool overflow;
        noInterrupts();
        for (int i = 0; i < KEY_WORDS; i++) snap[i] = s88Packed[i];
        bits = s88BitCount;
        overflow = s88Overflow;
        s88DataReady = false;
        interrupts();

        lastBits = bits;
        bool changed = (bits != prevBits);
        for (int i = 0; i < KEY_WORDS; i++) if (snap[i] != prevSnap[i]) changed = true;

        if (debugLevel >= 3 || (debugLevel >= 2 && changed)) {
            Serial.printf("S88: %u ", bits);
            printBits(snap, bits);
            if (overflow) Serial.print(" (UEBERLAUF)");
            Serial.println();
        }
        for (int i = 0; i < KEY_WORDS; i++) prevSnap[i] = snap[i];
        prevBits = bits;
    }

    // KEY-Reset (jeder Tastenscan der CPU), nur Level 3
    if (debugLevel >= 3 && now - lastKeyPrint >= 50) {
        uint32_t r = keyResets;
        if (r != lastKeyPrinted) {
            lastKeyPrinted = r;
            lastKeyPrint = now;
            uint32_t period = dbgKeyPeriodUs;
            uint8_t level = dbgKeyTxLevel;
            Serial.printf("KEY: Reset #%lu, Zyklus %lu us, TX-FIFO-Rest %u Worte\n",
                          (unsigned long)r, (unsigned long)period, level);
        }
    }

    // Statusanzeige: Startsignal, Identifikation, Fehlermuster, sonst LED aus
    MllIdentUpdate();
    if (mllIdentActive) {
        startupSignalEnd = 0;                    // Identifikation hat Vorrang vor allem, auch vor dem Startsignal
        setSignal(SIG_IDENTITY);
    }
    else if (startupSignalEnd != 0) {
        int32_t remaining = (int32_t)(startupSignalEnd - now);   // Rest bis zum Ende von Startsignal + Pause
        if (remaining <= 0)                              startupSignalEnd = 0;
        else if (remaining > (int32_t)STARTUP_PAUSE)     setSignal(SIG_STARTUP);
        else                                             setSignal(SIG_OFF);   // Pause, damit das Startsignal sich vom Fehlerblinken abhebt
    }
    if (!mllIdentActive && startupSignalEnd == 0) {
        uint32_t us = time_us_32();
        uint32_t s88Last = dbgS88LastLoadUs, keyLast = dbgKeyLastResetUs;
        bool s88Ok = s88Last != 0 && (us - s88Last) < S88_TIMEOUT_US;
        bool keyOk = keyLast != 0 && (us - keyLast) < KEY_TIMEOUT_US;
        if (!s88Ok && !keyOk)     setSignal(SIG_NO_SIGNAL);
        else if (!s88Ok)          setSignal(SIG_NO_S88);
        else if (!keyOk)          setSignal(SIG_NO_MLL);
        else                      setSignal(SIG_OFF);
    }
    static uint32_t lastShow = 0;
    MobaLedLib.Update();
    if (now - lastShow >= 10) {      // 1 LED: 100 Hz reichen
        lastShow = now;
        FastLED.show();
    }

    // Status alle 5 s
    if (now - lastStatus >= 5000) {
        lastStatus = now;
        uint32_t f = s88Frames, r = keyResets;

        // Messwerte holen und für das nächste Fenster zurücksetzen
        uint32_t sPer, sMin, sMax, sIsr, kPer, kMin, kMax, kIsr;
        uint8_t kLevel, kBusy;
        noInterrupts();
        sPer = dbgS88PeriodUs; sMin = dbgS88PeriodMin; sMax = dbgS88PeriodMax; sIsr = dbgS88IsrMaxUs;
        kPer = dbgKeyPeriodUs; kMin = dbgKeyPeriodMin; kMax = dbgKeyPeriodMax; kIsr = dbgKeyIsrMaxUs;
        kLevel = dbgKeyTxLevel; kBusy = dbgDmaKeyBusy;
        dbgS88PeriodMin = 0xFFFFFFFF; dbgS88PeriodMax = 0; dbgS88IsrMaxUs = 0;
        dbgKeyPeriodMin = 0xFFFFFFFF; dbgKeyPeriodMax = 0; dbgKeyIsrMaxUs = 0;
        interrupts();

        if (debugLevel >= 1) {
            Serial.printf("> S88: %lu Frames (+%lu), %u Bits, Periode %lu us (%lu..%lu), ISR max %lu us\n",
                          (unsigned long)f, (unsigned long)(f - lastFrames), lastBits,
                          (unsigned long)sPer, (unsigned long)(sMin == 0xFFFFFFFF ? 0 : sMin), (unsigned long)sMax, (unsigned long)sIsr);
            unsigned taken = KEY_WORDS - kLevel;
            Serial.printf("> KEY: %lu Resets (+%lu), Zyklus %lu us (%lu..%lu), ISR max %lu us, TX-FIFO: %u Worte entnommen (ca. %u..%u Clocks)\n",
                          (unsigned long)r, (unsigned long)(r - lastResets),
                          (unsigned long)kPer, (unsigned long)(kMin == 0xFFFFFFFF ? 0 : kMin), (unsigned long)kMax, (unsigned long)kIsr,
                          taken, taken ? (taken - 1) * 32 + 1 : 0, taken * 32);
            Serial.printf("> Konfiguriert: %u KEY-Kanaele (Jumper %u), verworfene kurze S88-Frames: %lu\n",
                          keyChannels, optionValue, (unsigned long)s88ShortFrames);

            if (f == lastFrames)
                Serial.println("> WARNUNG: keine S88-Frames (Bus aus? Load-Flanke/Polaritaet? Verkabelung?)");
            else if (lastBits < keyChannels)
                Serial.println("> WARNUNG: weniger S88-Bits als konfiguriert, fehlende Kanaele werden als 0 gesendet");
            else if (lastBits > keyChannels + 1)   // +1: der S88-Frame kann ein Bit mehr enthalten (Clock beim Laden)
                Serial.println("> HINWEIS: mehr S88-Bits als konfiguriert, ueberzaehlige werden ignoriert");

            if (r == lastResets)
                Serial.println("> WARNUNG: keine Resets von der CPU (Kabel/Pegel/RESET-Pin? CPU laeuft?)");
            if (kBusy)
                Serial.println("> WARNUNG: DMA zum KEY-Ausgang war beim Reset noch aktiv");
        }
        lastFrames = f;
        lastResets = r;
    }
}
