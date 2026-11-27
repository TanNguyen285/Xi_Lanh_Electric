#include <Arduino.h>
#include <Wire.h>
#include <EEPROM.h>
#include <avr/wdt.h>
#include <avr/interrupt.h>
#include <util/delay.h>
#include <LiquidCrystal_I2C.h>

// =====================================================================
//  CẤU HÌNH
// =====================================================================
#define MODE_BUTTON_TOGGLE 1   // 1 = nhấn-nhả đổi mode (chỉ khi STOP); 0 = giữ nút LOW = 90mm

constexpr uint8_t PIN_DIR  = 5;
constexpr uint8_t PIN_PWM  = 11;
constexpr uint8_t PIN_MODE = 12;
constexpr uint8_t PIN_RUN  = 13;

constexpr uint8_t DIR_DOWN = HIGH;   // đảo nếu chiều thực tế ngược
constexpr uint8_t DIR_UP   = LOW;

constexpr uint8_t  PWM_MAX   = 255;
constexpr uint8_t  RAMP_STEP = 15;
constexpr unsigned long RAMP_MS     = 30;     // ramp ~ 17 nấc x 30ms = 510ms
constexpr unsigned long PAUSE_MS    = 200;
constexpr unsigned long DEBOUNCE_MS = 30;

// ---- Mode 90mm ----
constexpr unsigned long DOWN_LONG_MS   = 3500;  // Init: xuống hết hành trình (chạy full speed)
constexpr unsigned long RESUME_DOWN_MS = 500;   // RUN lại sau STOP: xuống an toàn
constexpr unsigned long UP_SHORT_MS    = 200;   // nhịp lên
constexpr unsigned long DOWN_SHORT_MS  = 200;   // nhịp xuống
constexpr unsigned long MAX_RUNS       = 100;   // đủ 100 chu kỳ thì tự dừng

// ---- Mode 30mm (giữ nguyên như code gốc) ----
constexpr unsigned long SINGLE_MS = 1000;

// ---------- Chống treo / tự kéo lên ----------
constexpr unsigned long RETRACT_MS = 3700;
constexpr uint8_t  WDT_RUN  = WDTO_120MS;
constexpr uint8_t  WDT_SLOW = WDTO_500MS;
constexpr uint8_t  ISR_UP_DUTY = 200;
constexpr unsigned ISR_DEADTIME_MS = 100;
constexpr int      EE_FLAG_ADDR = 0;
constexpr uint8_t  EE_FLAG_MAGIC = 0xA5;

// ---------- LCD ----------
constexpr uint8_t  LCD_ADDR = 0x27;
constexpr unsigned long LCD_SETTLE_MS = 1000;
constexpr unsigned long LCD_REINIT_MS = 0;      // 0 = tắt reinit (bật lại 30000 nếu cần)

// =====================================================================
//  NÚT BẤM
// =====================================================================
struct Button {
  uint8_t pin;
  int lastRaw = HIGH;
  int stable = HIGH;
  unsigned long tChange = 0;
  explicit Button(uint8_t p) : pin(p) {}

  bool pressedEvent(unsigned long now) {
    int raw = digitalRead(pin);
    if (raw != lastRaw) { lastRaw = raw; tChange = now; }
    if (now - tChange >= DEBOUNCE_MS && raw != stable) {
      stable = raw;
      return stable == LOW;
    }
    return false;
  }
};

// =====================================================================
//  TRẠNG THÁI
// =====================================================================
enum class Phase : uint8_t {
  Idle, Ramp, Pause,
  DownLong,     // Init mode 90: xuống hết hành trình
  ResumeDown,   // RUN lại sau STOP: xuống an toàn
  UpShort, DownShort,
  Single        // mode 30
};
enum class Stage : uint8_t { Init, Work };

Button runBtn(PIN_RUN);
Button modeBtn(PIN_MODE);

Phase phase = Phase::Idle;
Phase target = Phase::Idle;
volatile bool running = false;     // volatile vì ISR đọc
bool mode90 = false;
Stage stage90 = Stage::Init;       // mỗi lần bật nguồn/reset đều về Init
int  duty = 0;
unsigned long runs = 0;
unsigned long tRamp = 0, tMark = 0;
unsigned long tStopped = 0;

uint8_t mcusrCopy __attribute__((section(".noinit")));

// =====================================================================
//  KHỐI A: WATCHDOG + AN TOÀN
// =====================================================================
void wdtArm(uint8_t t) {
  const uint8_t bits = ((t & 0x08) ? _BV(WDP3) : 0) | (t & 0x07);
  cli();
  wdt_reset();
  WDTCSR = _BV(WDCE) | _BV(WDE);
  WDTCSR = _BV(WDIE) | _BV(WDE) | bits;
  sei();
}

ISR(WDT_vect) {
  analogWrite(PIN_PWM, 0);
  if (!running) return;              // đã dừng thì chỉ cắt PWM, KHÔNG kéo lên
  _delay_ms(ISR_DEADTIME_MS);
  digitalWrite(PIN_DIR, DIR_UP);
  analogWrite(PIN_PWM, ISR_UP_DUTY);
}

void wdtEarlyOff() __attribute__((naked, used, section(".init3")));
void wdtEarlyOff() {
  mcusrCopy = MCUSR;
  MCUSR = 0;
  wdt_disable();
}

void setActiveFlag(bool on) {
  EEPROM.update(EE_FLAG_ADDR, on ? EE_FLAG_MAGIC : 0);
}

// =====================================================================
//  KHỐI B: MOTOR
// =====================================================================
// Giữ nguyên như code gốc: mode 30 (Single) chạy theo DIR_UP
uint8_t dirFor(Phase p) {
  return (p == Phase::DownLong || p == Phase::DownShort ||
          p == Phase::ResumeDown) ? DIR_DOWN : DIR_UP;
}

void stopMotor() {
  analogWrite(PIN_PWM, 0);
  digitalWrite(PIN_PWM, LOW);
  duty = 0;
}

void beginMove(Phase next, unsigned long now) {
  duty = 0;
  tRamp = now;
  target = next;
  digitalWrite(PIN_DIR, dirFor(next));
  analogWrite(PIN_PWM, 0);
  phase = Phase::Ramp;
}

void stopThen(Phase next, unsigned long now) {
  stopMotor();
  tMark = now;
  target = next;
  phase = Phase::Pause;
}

void stopAll() {
  setActiveFlag(false);              // xóa cờ TRƯỚC khi cắt motor
  stopMotor();
  running = false;
  phase = Phase::Idle;
  tStopped = millis();
}

void retractToTop() {
  int d = 0;
  unsigned long t0 = millis(), tStep = t0;
  digitalWrite(PIN_DIR, DIR_UP);
  while (millis() - t0 < RETRACT_MS) {
    wdt_reset();
    if (d < PWM_MAX && millis() - tStep >= RAMP_MS) {
      tStep = millis();
      d += RAMP_STEP;
      if (d > PWM_MAX) d = PWM_MAX;
      analogWrite(PIN_PWM, d);
    }
  }
  stopMotor();
}

void updateMotion(unsigned long now) {
  switch (phase) {
    case Phase::Ramp:
      if (now - tRamp >= RAMP_MS) {
        tRamp = now;
        duty += RAMP_STEP;
        if (duty > PWM_MAX) duty = PWM_MAX;
        analogWrite(PIN_PWM, duty);
        if (duty >= PWM_MAX) {
          if (target != Phase::Single) tMark = now;  // tính giờ từ lúc full speed (mode 30 giữ nguyên)
          phase = target;
        }
      }
      break;

    case Phase::Pause:
      if (now - tMark >= PAUSE_MS) beginMove(target, now);
      break;

    // ---- Giai đoạn 1: Init ----
    case Phase::DownLong:
      if (now - tMark >= DOWN_LONG_MS) {
        stage90 = Stage::Work;               // Init xong, vào Work
        stopThen(Phase::UpShort, now);
      }
      break;

    // ---- Giai đoạn 2: Work ----
    case Phase::ResumeDown:
      if (now - tMark >= RESUME_DOWN_MS) stopThen(Phase::UpShort, now);
      break;

    case Phase::UpShort:
      if (now - tMark >= UP_SHORT_MS) stopThen(Phase::DownShort, now);
      break;

    case Phase::DownShort:
      if (now - tMark >= DOWN_SHORT_MS) {
        runs++;
        if (runs >= MAX_RUNS) stopAll();     // đủ 100 chu kỳ, dừng ở điểm cuối hành trình
        else stopThen(Phase::UpShort, now);
      }
      break;

    // ---- Mode 30mm ----
    case Phase::Single:
      if (now - tMark >= SINGLE_MS) stopAll();
      break;

    case Phase::Idle:
      break;
  }
}

// =====================================================================
//  KHỐI C: LCD
// =====================================================================
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);

int8_t shownMode = -1, shownRun = -1;
unsigned long shownRuns = ~0UL;
unsigned long tLcdReinit = 0;

bool lcdSafeNow(unsigned long now) {
  if (!running) return (now - tStopped) >= LCD_SETTLE_MS;
  if (phase != Phase::Pause) return false;
  const unsigned long inPause = now - tMark;
  return inPause >= 30 && inPause <= (PAUSE_MS - 60);
}

void updateDisplay() {
  if ((int8_t)mode90 != shownMode) {
    lcd.setCursor(0, 0);
    lcd.print(mode90 ? "Mode:90mm " : "Mode:30mm ");
    shownMode = mode90;
    return;
  }
  if ((int8_t)running != shownRun) {
    lcd.setCursor(11, 0);
    lcd.print(running ? "RUN " : "STOP");
    shownRun = running;
    return;
  }
  if (runs != shownRuns) {
    lcd.setCursor(0, 1);
    lcd.print("Runs:");
    lcd.print(runs);
    lcd.print("   ");
    shownRuns = runs;
    return;
  }
}

void lcdTask(unsigned long now) {
  if (!lcdSafeNow(now)) return;

  if (LCD_REINIT_MS && !running && (now - tLcdReinit) >= LCD_REINIT_MS) {
    tLcdReinit = now;
    wdtArm(WDT_SLOW);
    lcd.init();
    lcd.backlight();
    wdtArm(WDT_RUN);
    shownMode = -1; shownRun = -1; shownRuns = ~0UL;
    return;
  }
  updateDisplay();
}

// =====================================================================
//  KHỐI D: BẮT ĐẦU CHẠY
// =====================================================================
void startRun() {
  setActiveFlag(true);
  running = true;
  if (mode90 && runs >= MAX_RUNS) runs = 0;   // đã đủ 100 trước đó: bắt đầu đợt mới

  for (uint8_t i = 0; i < 3; i++) { updateDisplay(); wdt_reset(); }
  const unsigned long now = millis();
  tMark = now;

  Phase first;
  if (!mode90)                      first = Phase::Single;      // mode 30: như cũ
  else if (stage90 == Stage::Init)  first = Phase::DownLong;    // lần đầu: xuống 3.5s
  else                              first = Phase::ResumeDown;  // RUN lại: xuống 0.5s rồi lặp
  beginMove(first, now);
}

// =====================================================================
//  SETUP
// =====================================================================
void setup() {
  wdt_disable();
  digitalWrite(PIN_PWM, LOW);
  digitalWrite(PIN_DIR, DIR_UP);
  pinMode(PIN_DIR, OUTPUT);
  pinMode(PIN_PWM, OUTPUT);
  pinMode(PIN_MODE, INPUT_PULLUP);
  pinMode(PIN_RUN, INPUT_PULLUP);
  wdtArm(WDT_SLOW);

#if defined(WIRE_HAS_TIMEOUT)
  Wire.setWireTimeout(3000, true);
#endif

  const bool recovered = (EEPROM.read(EE_FLAG_ADDR) == EE_FLAG_MAGIC);
  if (recovered) {
    retractToTop();
    setActiveFlag(false);
  }

  lcd.init();
  lcd.backlight();

  // Hiện nguyên nhân reset ~1.5s (để tìm lỗi treo)
  if (recovered) { lcd.setCursor(0, 0); lcd.print("Reset-da keo len"); }
  lcd.setCursor(0, 1);
  lcd.print((mcusrCopy & _BV(WDRF))  ? "RST:WDT " :
            (mcusrCopy & _BV(BORF))  ? "RST:BOR " :
            (mcusrCopy & _BV(EXTRF)) ? "RST:EXT " :
            (mcusrCopy & _BV(PORF))  ? "RST:POR " : "RST:?   ");
  for (uint8_t i = 0; i < 15; i++) { delay(100); wdt_reset(); }
  lcd.clear();

  wdtArm(WDT_RUN);
  tLcdReinit = tStopped = millis();
}

// =====================================================================
//  LOOP
// =====================================================================
void loop() {
  wdt_reset();
  const unsigned long now = millis();

  // Đang ở Init mode 90 (xuống 3.5s): KHÓA mọi nút
  const bool locked = running && mode90 && (stage90 == Stage::Init);

  const bool modePressed = modeBtn.pressedEvent(now);   // luôn đọc để giữ trạng thái chống dội
  const bool runPressed  = runBtn.pressedEvent(now);

  if (!locked) {
#if MODE_BUTTON_TOGGLE
    if (modePressed && !running) mode90 = !mode90;
#else
    if (!running) mode90 = (digitalRead(PIN_MODE) == LOW);
#endif
    if (runPressed) {
      if (running) stopAll();
      else         startRun();
    }
  }

  if (running) updateMotion(millis());
  lcdTask(millis());
}