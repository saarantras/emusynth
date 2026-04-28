// emusynth -- Phase 1: Arduino Uno solenoid-pulse emulator for the
// Applied Biosystems 3400 DNA Synthesizer (cycle script LV200-PO).
//
// Outputs valve activations on D2-D11 matching the real cycle-script
// timing, scaled by a user-settable dilation factor. Serial control at
// 115200 baud; live status on a 16x2 HD44780 LCD (4-bit mode, A0-A5).
//
// See PLAN.md and WIRING.md for pinout and protocol details.

#include <LiquidCrystal.h>
#include <avr/pgmspace.h>

// ---- Valve output pins (Uno D2-D11) ----
static const uint8_t PIN_A    = 2;   // V31 amidite A
static const uint8_t PIN_G    = 3;   // V32 amidite G
static const uint8_t PIN_C    = 4;   // V33 amidite C
static const uint8_t PIN_T    = 5;   // V34 amidite T
static const uint8_t PIN_TET  = 6;   // V35 tetrazole
static const uint8_t PIN_COL1 = 7;   // V17
static const uint8_t PIN_COL2 = 8;   // V18
static const uint8_t PIN_COL3 = 9;   // V19
static const uint8_t PIN_COL4 = 10;  // V20
static const uint8_t PIN_DONE = 11;  // pulses HIGH ~100ms on synthesis completion
                                     // (Pi edge-triggers an interrupt to stop decoding)

// PIN_DONE is excluded here -- it's not a "valve" line, it's an event pulse
// driven explicitly on synthesis completion, so it shouldn't be touched by
// applyMask() / allOff() during normal cycle execution.
static const uint8_t VALVE_PINS[] = {
  PIN_A, PIN_G, PIN_C, PIN_T, PIN_TET,
  PIN_COL1, PIN_COL2, PIN_COL3, PIN_COL4
};
static const uint8_t NUM_VALVES = sizeof(VALVE_PINS);

// Bitmask positions (must match VALVE_PINS index order).
static const uint16_t M_A     = 1 << 0;
static const uint16_t M_G     = 1 << 1;
static const uint16_t M_C     = 1 << 2;
static const uint16_t M_T     = 1 << 3;
static const uint16_t M_TET   = 1 << 4;
static const uint16_t M_COL1  = 1 << 5;
static const uint16_t M_COL2  = 1 << 6;
static const uint16_t M_COL3  = 1 << 7;
static const uint16_t M_COL4  = 1 << 8;
// Bit 9 is reserved (was M_OTHER). Cycle-step tables that previously set
// M_OTHER as a phase marker now leave it 0 -- the dedicated PIN_DONE replaces
// the phase-marker role on the Pi side.
static const uint16_t M_OTHER = 0;

static const uint8_t PIN_HEARTBEAT = 13;
static const uint8_t PIN_BUZZER    = 13;  // shares D13 with heartbeat LED;
                                          // tone() and digitalWrite() coexist (tone takes
                                          // over briefly, heartbeat resumes after).
static const uint8_t PIN_PI_STOP   = 12;  // input from Pi: pulse HIGH to abort
                                          // external 10k pulldown to GND required

// ---- LCD ----
LiquidCrystal lcd(A0, A1, A2, A3, A4, A5);  // RS, E, D4-D7

// ---- Cycle-step table ----
// Durations are ms at 1.0x dilation. Taken from 3400 User Guide Appendix A,
// cycle script LV200-PO. Amidite/column masks are added at runtime based on
// the active base and column. Everything else (TCA/ACN/DCM/Cap/Iodine) maps
// to M_OTHER for v1.
struct Step {
  uint16_t mask_fixed;   // always-on valves for this step (TET, OTHER, etc.)
  uint8_t  flags;        // bit0=use_active_base, bit1=use_active_col
  uint16_t duration_ms;  // at 1.0x
  const char* label;     // PROGMEM string, <=15 chars fits on LCD row 2
};
#define F_BASE 0x01
#define F_COL  0x02

// Phase labels (PROGMEM).
const char LBL_DETRIT[] PROGMEM = "Detritylate";
const char LBL_COUPLE[] PROGMEM = "Couple";
const char LBL_CAP[]    PROGMEM = "Cap";
const char LBL_OX[]     PROGMEM = "Oxidize";
const char LBL_WASH[]   PROGMEM = "Wash";

// Step labels.
const char S_BLOCKVENT[] PROGMEM = "BlockVent";
const char S_PRESS_TCA[] PROGMEM = "PressTCA";
const char S_PRESS_ACN[] PROGMEM = "PressACN";
const char S_PRESS_DCM[] PROGMEM = "PressDCM";
const char S_DCM_WASTE[] PROGMEM = "DCMtoCWaste";
const char S_TCA_WASTE[] PROGMEM = "TCAtoCWaste";
const char S_FLUSH[]     PROGMEM = "FlushCWaste";
const char S_ACN_WASTE[] PROGMEM = "ACNtoCWaste";
const char S_REVFLUSH[]  PROGMEM = "ReverseFlush";
const char S_PRESS_AMID[]PROGMEM = "PressAmidite";
const char S_TET_PUSH[]  PROGMEM = "TetPush";
const char S_COUPLE[]    PROGMEM = "Coupling";
const char S_PRESS_CAP[] PROGMEM = "PressCapAB";
const char S_CAP_COL[]   PROGMEM = "CapToCol";
const char S_PRESS_I2[]  PROGMEM = "PressI2";
const char S_OX_COL[]    PROGMEM = "OxToCol";

// Detritylate procedure (per base). See LV200-PO Appendix A, page A-45.
const Step PROC_DETRIT[] PROGMEM = {
  {M_OTHER,        F_COL,           2000, S_BLOCKVENT},
  {M_OTHER,        F_COL,           2000, S_PRESS_TCA},
  {M_OTHER,        F_COL,           2000, S_PRESS_ACN},
  {M_OTHER,        F_COL,           2000, S_PRESS_DCM},
  {M_OTHER,        F_COL,          20000, S_DCM_WASTE},
  {M_OTHER,        F_COL,          60000, S_TCA_WASTE},
  {M_OTHER,        F_COL,           6000, S_FLUSH},
  {M_OTHER,        F_COL,          11000, S_ACN_WASTE},
  {M_OTHER,        F_COL,           6000, S_FLUSH},
  {M_OTHER,        F_COL,          11000, S_ACN_WASTE},
  {M_OTHER,        F_COL,           6000, S_REVFLUSH},
};

// Couple procedure (per base). TET_PUSH uses TET without base. COUPLE fires
// the active base + TET together for CTIME (20s at 1.0x).
const Step PROC_COUPLE[] PROGMEM = {
  {M_OTHER,        F_BASE | F_COL,  3000, S_PRESS_AMID},
  {M_TET,          F_BASE | F_COL,  2000, S_TET_PUSH},
  {M_TET,          F_BASE | F_COL, 20000, S_COUPLE},
  {M_OTHER,        F_COL,           6000, S_FLUSH},
};

// Cap procedure (per base).
const Step PROC_CAP[] PROGMEM = {
  {M_OTHER,        F_COL,           3000, S_PRESS_CAP},
  {M_OTHER,        F_COL,          10000, S_CAP_COL},
  {M_OTHER,        F_COL,           6000, S_ACN_WASTE},
};

// Oxidize procedure (per base).
const Step PROC_OX[] PROGMEM = {
  {M_OTHER,        F_COL,           3000, S_PRESS_I2},
  {M_OTHER,        F_COL,          15000, S_OX_COL},
  {M_OTHER,        F_COL,           6000, S_ACN_WASTE},
};

// Final wash.
const Step PROC_WASH[] PROGMEM = {
  {M_OTHER,        F_COL,          10000, S_ACN_WASTE},
};

struct Proc {
  const Step* steps;
  uint8_t     n;
  const char* label;
};
const Proc PROCS[] PROGMEM = {
  {PROC_DETRIT, sizeof(PROC_DETRIT)/sizeof(Step), LBL_DETRIT},
  {PROC_COUPLE, sizeof(PROC_COUPLE)/sizeof(Step), LBL_COUPLE},
  {PROC_CAP,    sizeof(PROC_CAP)   /sizeof(Step), LBL_CAP},
  {PROC_OX,     sizeof(PROC_OX)    /sizeof(Step), LBL_OX},
  {PROC_WASH,   sizeof(PROC_WASH)  /sizeof(Step), LBL_WASH},
};
static const uint8_t NUM_PROCS = sizeof(PROCS)/sizeof(Proc);

// ---- State ----
enum State { ST_IDLE, ST_RUNNING, ST_STREAMING };
static State state = ST_IDLE;

// Short LOAD buffer (kept for convenience / smoke tests).
static char     seq[129];
static uint16_t seq_len = 0;
static uint16_t seq_pos = 0;

// Streaming mode: sequence lives on the host, Uno sees one base at a time.
// Capacities are 32-bit so we can handle plasmid-sized sequences (kilobases).
static uint32_t stream_total = 0;
static uint32_t stream_pos   = 0;

// Ring buffer of pre-received bases. The line handler enqueues; loop() pops
// one per synthesis cycle. Decouples serial reception from cycle execution
// (avoids re-entering runOneBase from within runProc's serial poll).
#define STREAM_Q_SIZE 32  // must be a power of 2 for the mask below
static char    stream_q[STREAM_Q_SIZE];
static uint8_t stream_q_head = 0;
static uint8_t stream_q_tail = 0;
static inline uint8_t streamQCount() {
  return (uint8_t)((stream_q_tail - stream_q_head) & (STREAM_Q_SIZE - 1));
}
static inline bool streamQEmpty() { return stream_q_head == stream_q_tail; }
static inline bool streamQFull()  { return streamQCount() == STREAM_Q_SIZE - 1; }
static inline void streamQPush(char c) {
  stream_q[stream_q_tail] = c;
  stream_q_tail = (stream_q_tail + 1) & (STREAM_Q_SIZE - 1);
}
static inline char streamQPop() {
  char c = stream_q[stream_q_head];
  stream_q_head = (stream_q_head + 1) & (STREAM_Q_SIZE - 1);
  return c;
}
static inline void streamQReset() { stream_q_head = stream_q_tail = 0; }

static uint8_t active_col = 1;     // 1..4
static float   dilation = 1.0f;    // 1.0 = realtime, 0.01 = 100x faster
static unsigned long last_heartbeat = 0;

// ---- Helpers ----
static uint16_t baseMask(char b) {
  switch (b) {
    case 'A': case 'a': return M_A;
    case 'G': case 'g': return M_G;
    case 'C': case 'c': return M_C;
    case 'T': case 't': return M_T;
    default:            return 0;
  }
}

static uint16_t colMask(uint8_t col) {
  switch (col) {
    case 1: return M_COL1;
    case 2: return M_COL2;
    case 3: return M_COL3;
    case 4: return M_COL4;
    default: return 0;
  }
}

static void applyMask(uint16_t mask) {
  for (uint8_t i = 0; i < NUM_VALVES; i++) {
    digitalWrite(VALVE_PINS[i], (mask >> i) & 1);
  }
}

static void allOff() { applyMask(0); }

// Display pos/total reflect whichever mode is active.
static uint32_t displayPos() {
  return (state == ST_STREAMING) ? (stream_pos + 1) : (uint32_t)(seq_pos + 1);
}
static uint32_t displayTotal() {
  return (state == ST_STREAMING) ? stream_total : (uint32_t)seq_len;
}

static void lcdPhase(const char* phase_p, char base) {
  lcd.clear();
  lcd.setCursor(0, 0);
  // Row 0: "12345/67890 A C1" -- compact for big counts.
  lcd.print(displayPos());
  lcd.print('/');
  lcd.print(displayTotal());
  lcd.print(' ');
  lcd.print(base);
  lcd.print(F(" C"));
  lcd.print(active_col);
  lcd.setCursor(0, 1);
  char buf[17];
  strncpy_P(buf, phase_p, 16);
  buf[16] = 0;
  lcd.print(buf);
}

// Read a Step from PROGMEM into SRAM.
static void readStep(const Step* src, Step* dst) {
  memcpy_P(dst, src, sizeof(Step));
}
static void readProc(uint8_t idx, Proc* dst) {
  memcpy_P(dst, &PROCS[idx], sizeof(Proc));
}

static void traceEmit(unsigned long t_ms, const char* phase_p, char base,
                      uint16_t valves, const char* step_p) {
  char pbuf[16]; strncpy_P(pbuf, phase_p, 15); pbuf[15] = 0;
  char sbuf[16]; strncpy_P(sbuf, step_p, 15);  sbuf[15] = 0;
  Serial.print(F("[t=")); Serial.print(t_ms);
  Serial.print(F("ms] phase=")); Serial.print(pbuf);
  Serial.print(F(" base=")); Serial.print(base);
  Serial.print(F(" col=")); Serial.print(active_col);
  Serial.print(F(" step=")); Serial.print(sbuf);
  Serial.print(F(" valves=0x"));
  Serial.println(valves, HEX);
}

// Forward declaration (defined below, called from runProc).
static void handleSerialPoll();

// Run one procedure. Returns false if STOP was requested mid-run.
static bool runProc(uint8_t proc_idx, char base) {
  Proc p; readProc(proc_idx, &p);
  uint16_t bm = baseMask(base);
  uint16_t cm = colMask(active_col);
  for (uint8_t i = 0; i < p.n; i++) {
    Step s; readStep(&p.steps[i], &s);
    uint16_t mask = s.mask_fixed;
    if (s.flags & F_BASE) mask |= bm;
    if (s.flags & F_COL)  mask |= cm;
    applyMask(mask);
    lcdPhase(p.label, base);
    traceEmit(millis(), p.label, base, mask, s.label);
    // Scaled delay, responsive to STOP. No floor: at very small DIL the
    // step is ~instant, gated only by applyMask() + traceEmit() overhead.
    unsigned long dur = (unsigned long)(s.duration_ms * dilation);
    unsigned long t0 = millis();
    while (millis() - t0 < dur) {
      if (Serial.available()) {
        // Peek for STOP without consuming the full buffer here; the main
        // loop will process it. We just bail out.
        // Actual STOP handling happens in loop() via handleSerial().
      }
      // Pi-driven abort: if the Pi pulses PIN_PI_STOP HIGH, stop immediately.
      if (digitalRead(PIN_PI_STOP) == HIGH) {
        showCapitiInterrupt();
        state = ST_IDLE;
        streamQReset();
        allOff();
        return false;
      }
      // Bail only on STOP (state -> IDLE). RUNNING and STREAMING both continue.
      if (state == ST_IDLE) { allOff(); return false; }
      // heartbeat
      unsigned long now = millis();
      if (now - last_heartbeat > 250) {
        last_heartbeat = now;
        digitalWrite(PIN_HEARTBEAT, !digitalRead(PIN_HEARTBEAT));
      }
      // let serial drive state transitions
      handleSerialPoll();
      delay(1);
    }
  }
  allOff();
  return true;
}

// Display the CAPITI INTERRUPT screen + serial line, including the count of
// bases completed before the abort. Reads `state` to pick the right counter,
// so call this BEFORE setting state to ST_IDLE.
static void showCapitiInterrupt() {
  uint32_t done  = (state == ST_STREAMING) ? stream_pos   : (uint32_t)seq_pos;
  uint32_t total = (state == ST_STREAMING) ? stream_total : (uint32_t)seq_len;
  Serial.print(F("CAPITI INTERRUPT @ "));
  Serial.print(done); Serial.print('/'); Serial.print(total);
  Serial.println(F(" nt"));
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(F("CAPITI INTERRUPT"));
  lcd.setCursor(0, 1);
  lcd.print(F("@ "));
  lcd.print(done);
  lcd.print('/');
  lcd.print(total);
  lcd.print(F(" nt"));
}

// Pulse PIN_DONE HIGH for ~100 ms. The Pi sees a clean rising edge and
// interrupts its decoder. Called once per synthesis completion.
static void pulseDone() {
  digitalWrite(PIN_DONE, HIGH);
  delay(100);
  digitalWrite(PIN_DONE, LOW);
}

// Run all 5 cycle procedures for one base. Returns false if STOP was issued.
static bool runOneBase(char base) {
  for (uint8_t p = 0; p < NUM_PROCS; p++) {
    if (!runProc(p, base)) return false;
  }
  allOff();
  return true;
}

// ---- Serial protocol ----
static char   line_buf[64];
static uint8_t line_len = 0;

static void printOK()  { Serial.println(F("OK")); }
static void printErr(const __FlashStringHelper* m) {
  Serial.print(F("ERR ")); Serial.println(m);
}

static void doStatus() {
  Serial.print(F("STATUS state="));
  switch (state) {
    case ST_RUNNING:   Serial.print(F("RUNNING"));   break;
    case ST_STREAMING: Serial.print(F("STREAMING")); break;
    default:           Serial.print(F("IDLE"));      break;
  }
  if (state == ST_STREAMING) {
    Serial.print(F(" stream_total=")); Serial.print(stream_total);
    Serial.print(F(" stream_pos="));   Serial.print(stream_pos);
  } else {
    Serial.print(F(" seq_len=")); Serial.print(seq_len);
    Serial.print(F(" pos="));     Serial.print(seq_pos);
  }
  Serial.print(F(" col=")); Serial.print(active_col);
  Serial.print(F(" dil=")); Serial.println(dilation, 4);
}

// Returns true if `s` starts with `kw` (case-insensitive) followed by end-of-
// string or whitespace. Does not modify s.
static bool startsWith(const char* s, const char* kw) {
  while (*kw) {
    char a = *s++; char b = *kw++;
    if (a >= 'a' && a <= 'z') a -= 32;
    if (a != b) return false;
  }
  return *s == 0 || *s == ' ' || *s == '\t';
}

// In streaming mode, enqueue a line of base characters (whitespace ignored).
// loop() drains the queue and runs one cycle per base. We do NOT execute
// cycles here, to avoid re-entering runOneBase from runProc's serial poll.
static void streamConsume(char* line) {
  for (char* p = line; *p; p++) {
    char b = *p;
    if (b == ' ' || b == '\t' || b == '\r' || b == '\n') continue;
    if (b >= 'a' && b <= 'z') b -= 32;
    if (!baseMask(b)) {
      printErr(F("bad base in stream"));
      state = ST_IDLE;
      allOff();
      return;
    }
    if (streamQFull()) {
      // Backpressure: host should pace itself by NEXT replies. Tell it.
      printErr(F("queue full"));
      return;
    }
    streamQPush(b);
  }
}

static void handleLine(char* s) {
  // In streaming mode, only STOP / END / STATUS / DIL are recognized as
  // commands; anything else is treated as a stream of base characters.
  if (state == ST_STREAMING) {
    if (startsWith(s, "STOP")) {
      state = ST_IDLE; allOff(); streamQReset(); printOK(); return;
    }
    if (startsWith(s, "END")) {
      Serial.print(F("DONE streamed ")); Serial.println(stream_pos);
      state = ST_IDLE; allOff(); streamQReset(); return;
    }
    if (startsWith(s, "STATUS")) { doStatus(); return; }
    if (startsWith(s, "DIL")) {
      const char* a = s + 3; while (*a == ' ') a++;
      float d = atof(a);
      if (d <= 0.0f || d > 100.0f) { printErr(F("dil range")); return; }
      dilation = d; printOK(); return;
    }
    streamConsume(s);
    return;
  }

  // Uppercase the first token.
  char* cmd = s;
  while (*s && *s != ' ') { if (*s >= 'a' && *s <= 'z') *s -= 32; s++; }
  char* arg = (*s == ' ') ? s + 1 : s;
  if (*s) *s = 0;

  if (!strcmp(cmd, "LOAD")) {
    if (state == ST_RUNNING) { printErr(F("busy")); return; }
    uint8_t n = 0;
    for (char* p = arg; *p && n < 128; p++) {
      if (*p == '\r' || *p == '\n' || *p == ' ') continue;
      if (!baseMask(*p)) { printErr(F("bad base")); return; }
      seq[n++] = (*p >= 'a' && *p <= 'z') ? *p - 32 : *p;
    }
    if (n == 0) { printErr(F("empty")); return; }
    seq[n] = 0;
    seq_len = n;
    seq_pos = 0;
    Serial.print(F("OK loaded ")); Serial.print(n); Serial.println(F(" bases"));
  } else if (!strcmp(cmd, "COL")) {
    int c = atoi(arg);
    if (c < 1 || c > 4) { printErr(F("col 1-4")); return; }
    active_col = c;
    printOK();
  } else if (!strcmp(cmd, "DIL")) {
    float d = atof(arg);
    if (d <= 0.0f || d > 100.0f) { printErr(F("dil range")); return; }
    dilation = d;
    printOK();
  } else if (!strcmp(cmd, "RUN")) {
    if (state != ST_IDLE)      { printErr(F("busy")); return; }
    if (seq_len == 0)          { printErr(F("no sequence loaded")); return; }
    state = ST_RUNNING;
    seq_pos = 0;
    printOK();
  } else if (!strcmp(cmd, "STREAM")) {
    if (state != ST_IDLE) { printErr(F("busy")); return; }
    // Args: <length> <col>
    char* end = arg;
    uint32_t len = strtoul(arg, &end, 10);
    while (*end == ' ') end++;
    int c = atoi(end);
    if (len == 0)          { printErr(F("bad len")); return; }
    if (c < 1 || c > 4)    { printErr(F("col 1-4")); return; }
    active_col = c;
    stream_total = len;
    stream_pos   = 0;
    streamQReset();
    state = ST_STREAMING;
    Serial.print(F("OK stream len=")); Serial.print(len);
    Serial.print(F(" col=")); Serial.println(c);
    Serial.println(F("READY"));
  } else if (!strcmp(cmd, "END")) {
    if (state == ST_STREAMING) {
      Serial.print(F("DONE streamed ")); Serial.println(stream_pos);
      state = ST_IDLE;
      allOff();
    } else {
      printErr(F("not streaming"));
    }
  } else if (!strcmp(cmd, "BEEP")) {
    // manual beep for hardware sanity check
    tone(PIN_BUZZER, 1500, 80);
    printOK();
  } else if (!strcmp(cmd, "STOP")) {
    state = ST_IDLE;
    allOff();
    printOK();
  } else if (!strcmp(cmd, "STATUS")) {
    doStatus();
  } else if (!strcmp(cmd, "")) {
    // ignore blank
  } else {
    printErr(F("unknown cmd"));
  }
}

static void handleSerialPoll() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      line_buf[line_len] = 0;
      handleLine(line_buf);
      line_len = 0;
    } else if (line_len < sizeof(line_buf) - 1) {
      line_buf[line_len++] = c;
    } else {
      line_len = 0;  // overflow: drop
      printErr(F("line too long"));
    }
  }
}

// ---- Arduino entry points ----
void setup() {
  for (uint8_t i = 0; i < NUM_VALVES; i++) {
    pinMode(VALVE_PINS[i], OUTPUT);
    digitalWrite(VALVE_PINS[i], LOW);
  }
  pinMode(PIN_HEARTBEAT, OUTPUT);
  pinMode(PIN_PI_STOP, INPUT);  // external 10k pulldown -- see WIRING.md
  Serial.begin(115200);
  lcd.begin(16, 2);
  lcd.print(F("emusynth v0.4"));
  lcd.setCursor(0, 1);
  lcd.print(F("IDLE"));
  pinMode(PIN_DONE, OUTPUT);
  digitalWrite(PIN_DONE, LOW);
  Serial.println(F("emusynth v0.4 ready"));
  Serial.println(F("cmds: LOAD <seq> | COL <1-4> | DIL <f> | RUN | STOP | STATUS"));
  Serial.println(F("      STREAM <len> <col> ... <bases> ... END | BEEP"));
}

void loop() {
  // Edge-detect the Pi STOP line so the buzzer fires even when idle (handy
  // for hardware troubleshooting without starting a synthesis first).
  static bool prev_pi_stop = false;
  bool now_pi_stop = (digitalRead(PIN_PI_STOP) == HIGH);
  if (now_pi_stop && !prev_pi_stop) {
    tone(PIN_BUZZER, 1500, 80);  // 1.5 kHz, 80 ms beep
  }
  prev_pi_stop = now_pi_stop;

  // Loop-level abort: catches Pi-stop even at high DIL where runProc's
  // busy-wait body never executes (dur=0 skips the inner Pi-stop check).
  // Acts only between bases, so it fires within ~75 ms of the pulse.
  if (now_pi_stop && state != ST_IDLE) {
    showCapitiInterrupt();
    state = ST_IDLE;
    streamQReset();
    allOff();
    return;
  }

  handleSerialPoll();
  if (state == ST_RUNNING) {
    if (seq_pos >= seq_len) {
      state = ST_IDLE;
      allOff();
      pulseDone();
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print(F("SYNTHESIS DONE"));
      lcd.setCursor(0, 1);
      lcd.print(seq_len);
      lcd.print(F(" bases"));
      Serial.print(F("DONE synthesized "));
      Serial.println(seq_len);
      return;
    }
    char base = seq[seq_pos];
    if (!runOneBase(base)) return;   // STOP mid-base
    seq_pos++;
  } else if (state == ST_STREAMING && !streamQEmpty()) {
    char base = streamQPop();
    if (!runOneBase(base)) return;   // STOP mid-base
    stream_pos++;
    Serial.print(F("NEXT ")); Serial.println(stream_pos);
    if (stream_pos >= stream_total) {
      state = ST_IDLE;
      allOff();
      pulseDone();
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print(F("SYNTHESIS DONE"));
      lcd.setCursor(0, 1);
      lcd.print(stream_pos);
      lcd.print(F(" bases"));
      Serial.print(F("DONE streamed ")); Serial.println(stream_pos);
    }
  }
}
