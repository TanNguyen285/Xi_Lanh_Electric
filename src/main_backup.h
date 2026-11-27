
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
constexpr unsigned long RAMP_MS      = 30;
constexpr unsigned long PAUSE_MS     = 200;
constexpr unsigned long DOWN_LONG_MS = 3500;   // mode 90: chặng xuống hết hành trình
constexpr unsigned long SHORT_MS     = 200;    // mode 90: nhịp lên/xuống ngắn
constexpr unsigned long SINGLE_MS    = 1000;   // mode 30: chạy một lần rồi dừng
constexpr unsigned long DEBOUNCE_MS  = 30;

// ---------- Chống treo / tự kéo lên ----------
constexpr unsigned long RETRACT_MS = 3700;     // chỉnh theo hành trình thật của máy
constexpr uint8_t  WDT_RUN  = WDTO_120MS;
constexpr uint8_t  WDT_SLOW = WDTO_500MS;      // dùng khi lcd.init()
constexpr uint8_t  ISR_UP_DUTY = 200;
constexpr unsigned ISR_DEADTIME_MS = 100;
constexpr int      EE_FLAG_ADDR = 0;
constexpr uint8_t  EE_FLAG_MAGIC = 0xA5;       // 0xA5 = đang dập

// ---------- LCD ----------
constexpr uint8_t  LCD_ADDR = 0x27;
constexpr unsigned long LCD_SETTLE_MS = 400;   // sau khi dừng, đợi yên nhiễu mới chạm LCD
constexpr unsigned long LCD_REINIT_MS = 30000; // 0 = tắt hẳn reinit

// =====================================================================
//  NÚT BẤM
// =====================================================================
struct Button {
  uint8_t pin;
  int lastRaw = HIGH;
  int stable = HIGH;
  unsigned long tChange = 0;
  explicit Button(uint8_t p) : pin(p) {}

  // true đúng 1 lần khi vừa nhấn xuống (đã chống dội)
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
//  TRẠNG THÁI DÙNG CHUNG
// =====================================================================
// Mode 90: DownLong -> UpShort <-> DownShort (đếm Runs mỗi DownShort)
// Mode 30: Single (chạy một lần rồi dừng)
enum class Phase : uint8_t { Idle, Ramp, Pause, DownLong, UpShort, DownShort, Single };

Button runBtn(PIN_RUN);
Button modeBtn(PIN_MODE);

Phase phase = Phase::Idle;
Phase target = Phase::Idle;     // phase sẽ vào sau Ramp / Pause
bool running = false;
bool mode90 = false;
int  duty = 0;
unsigned long runs = 0;
unsigned long tRamp = 0, tMark = 0;
unsigned long tStopped = 0;     // lúc motor dừng gần nhất (LCD đợi yên nhiễu)

// =====================================================================
//  KHỐI A: WATCHDOG + AN TOÀN
// =====================================================================
// Bật WDT kiểu "ngắt rồi reset" với thời gian t (WDTO_xxx)
void wdtArm(uint8_t t) {
  const uint8_t bits = ((t & 0x08) ? _BV(WDP3) : 0) | (t & 0x07);
  cli();
  wdt_reset();
  WDTCSR = _BV(WDCE) | _BV(WDE);
  WDTCSR = _BV(WDIE) | _BV(WDE) | bits;
  sei();
}

// Loop treo: đảo chiều kéo LÊN, sau đó chip tự reset
ISR(WDT_vect) {
  analogWrite(PIN_PWM, 0);
  _delay_ms(ISR_DEADTIME_MS);
  digitalWrite(PIN_DIR, DIR_UP);
  analogWrite(PIN_PWM, ISR_UP_DUTY);
}

// Chạy rất sớm lúc khởi động: tắt WDT còn sót từ lần reset trước
void wdtEarlyOff() __attribute__((naked, used, section(".init3")));
void wdtEarlyOff() {
  MCUSR = 0;
  wdt_disable();
}

void setActiveFlag(bool on) {
  EEPROM.update(EE_FLAG_ADDR, on ? EE_FLAG_MAGIC : 0);
}

// =====================================================================
//  KHỐI B: MOTOR (không gọi gì liên quan LCD)
// =====================================================================
uint8_t dirFor(Phase p) {
  return (p == Phase::DownLong || p == Phase::DownShort) ? DIR_DOWN : DIR_UP;
}

void stopMotor() {
  analogWrite(PIN_PWM, 0);
  digitalWrite(PIN_PWM, LOW);
  duty = 0;
}

// Đặt chiều, tăng tốc từng nấc, rồi vào phase `next`
void beginMove(Phase next, unsigned long now) {
  duty = 0;
  tRamp = now;
  target = next;
  digitalWrite(PIN_DIR, dirFor(next));
  analogWrite(PIN_PWM, 0);
  phase = Phase::Ramp;
}

// Dừng, nghỉ PAUSE_MS rồi chạy phase `next`
void stopThen(Phase next, unsigned long now) {
  stopMotor();
  tMark = now;
  target = next;
  phase = Phase::Pause;
}

void stopAll() {
  stopMotor();
  running = false;
  phase = Phase::Idle;
  setActiveFlag(false);
  tStopped = millis();
}

// Kéo xi lanh lên sau reset do treo / mất điện (có ramp)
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
        if (duty >= PWM_MAX) phase = target;
      }
      break;

    case Phase::Pause:
      if (now - tMark >= PAUSE_MS) beginMove(target, now);
      break;

    case Phase::DownLong:
      if (now - tMark >= DOWN_LONG_MS) stopThen(Phase::UpShort, now);
      break;

    case Phase::UpShort:
      if (now - tMark >= SHORT_MS) stopThen(Phase::DownShort, now);
      break;

    case Phase::DownShort:
      if (now - tMark >= SHORT_MS) { runs++; stopThen(Phase::UpShort, now); }
      break;

    case Phase::Single:
      if (now - tMark >= SINGLE_MS) stopAll();
      break;

    case Phase::Idle:
      break;
  }
}

// =====================================================================
//  KHỐI C: LCD (phụ, chỉ vẽ khi có thay đổi và khi motor đứng yên)
// =====================================================================
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);

int8_t shownMode = -1, shownRun = -1;
unsigned long shownRuns = ~0UL;
unsigned long tLcdReinit = 0;

// Lúc nào được phép chạm LCD?
bool lcdSafeNow(unsigned long now) {
  if (!running) return (now - tStopped) >= LCD_SETTLE_MS;
  if (phase != Phase::Pause) return false;           // đang quay: cấm
  const unsigned long inPause = now - tMark;
  return inPause >= 30 && inPause <= (PAUSE_MS - 60); // cửa sổ giữa pha nghỉ
}

// Mỗi lần gọi chỉ ghi TỐI ĐA MỘT mục đã đổi (I2C chiếm rất ngắn)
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

  // Reinit rất hiếm, chỉ khi đang dừng (phòng LCD đơ do nhiễu)
  if (LCD_REINIT_MS && !running && (now - tLcdReinit) >= LCD_REINIT_MS) {
    tLcdReinit = now;
    wdtArm(WDT_SLOW);
    lcd.init();
    lcd.backlight();
    wdtArm(WDT_RUN);
    shownMode = -1; shownRun = -1; shownRuns = ~0UL;  // vẽ lại 1 lần sau init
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
  runs = 0;
  // Vẽ "RUN" + "Runs:0" ngay lúc motor còn đứng yên
  for (uint8_t i = 0; i < 3; i++) { updateDisplay(); wdt_reset(); }
  const unsigned long now = millis();   // lấy mốc thời gian SAU khi vẽ
  tMark = now;
  beginMove(mode90 ? Phase::DownLong : Phase::Single, now);
}

// =====================================================================
//  ARDUINO: SETUP
// =====================================================================
void setup() {
  wdt_disable();
  digitalWrite(PIN_PWM, LOW);           // mức thấp trước khi thành OUTPUT
  digitalWrite(PIN_DIR, DIR_UP);
  pinMode(PIN_DIR, OUTPUT);
  pinMode(PIN_PWM, OUTPUT);
  pinMode(PIN_MODE, INPUT_PULLUP);
  pinMode(PIN_RUN, INPUT_PULLUP);
  wdtArm(WDT_SLOW);

#if defined(WIRE_HAS_TIMEOUT)
  Wire.setWireTimeout(3000, true);      // I2C không kẹt vô hạn
#endif

  // Lần trước đang dập mà treo/mất điện -> kéo lên trước tiên
  const bool recovered = (EEPROM.read(EE_FLAG_ADDR) == EE_FLAG_MAGIC);
  if (recovered) {
    retractToTop();
    setActiveFlag(false);
  }

  lcd.init();
  lcd.backlight();
  if (recovered) {
    lcd.setCursor(0, 1);
    lcd.print("Reset-da keo len");
    for (uint8_t i = 0; i < 20; i++) { delay(100); wdt_reset(); }
    lcd.clear();
  }
  wdtArm(WDT_RUN);
  tLcdReinit = tStopped = millis();
}

// =====================================================================
//  ARDUINO: LOOP
// =====================================================================
void loop() {
  wdt_reset();                          // báo "còn sống" cho watchdog
  const unsigned long now = millis();

  // ---- 1. Nút bấm (ưu tiên cao nhất) ----
#if MODE_BUTTON_TOGGLE
  if (modeBtn.pressedEvent(now) && !running) mode90 = !mode90;
#else
  if (!running) mode90 = (digitalRead(PIN_MODE) == LOW);
#endif

  if (runBtn.pressedEvent(now)) {
    if (running) stopAll();
    else         startRun();
  }

  // ---- 2. Motor ----
  if (running) updateMotion(millis());

  // ---- 3. LCD (cuối cùng, tự bỏ qua khi không an toàn) ----
  lcdTask(millis());
}