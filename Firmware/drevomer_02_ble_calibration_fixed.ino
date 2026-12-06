#include <Arduino.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Preferences.h> 
#include <math.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, /* reset=*/ U8X8_PIN_NONE, /* clock=*/ 22, /* data=*/ 21);

#define ONE_WIRE_BUS 4  
#define ANALOG_PIN 35   
#define BUTTON_PIN 18

OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature sensors(&oneWire);
Preferences preferences; 

// ---------- ДИАПАЗОНЫ ИЗМЕРЕНИЯ (опорные резисторы) ----------
// Узел N = GPIO35 = второй электрод щупа + конденсатор на GND.
// Каждый опорный резистор идёт от узла N на свой пин-«землю»:
//   100 кОм -> GPIO32,   1 МОм -> GPIO33,   10 МОм -> GPIO27.
// Включён тот диапазон, чей пин = OUTPUT LOW («земля»); остальные пины = INPUT (отключены).
// Впишите 1 напротив тех резисторов, которые РЕАЛЬНО поставлены. Один резистор — один диапазон, автовыбора нет.
#define HAVE_100K 0
#define HAVE_1M   1      // сейчас: один резистор 1 МОм (GPIO33 или сразу на GND)
#define HAVE_10M  0      // если 1 — конденсатор на GPIO35 лучше 10 нФ
const bool  RANGE_ON[3]   = { HAVE_100K, HAVE_1M, HAVE_10M };
const int   RANGE_PIN[3]  = { 32, 33, 27 };
const float RANGE_R[3]    = { 100000.0, 1000000.0, 10000000.0 };   // Ом: впишите реальные значения резисторов
const char* RANGE_NAME[3] = { "100k", "1M", "10M" };
int clickCount = 0;                  // тройной клик — режим калибровки
unsigned long lastClickAt = 0;
const float NODE_C        = HAVE_10M ? 10e-9 : 100e-9;  // конденсатор на GPIO35, Ф
const float RANGE_LOW_MV  = 150.0;   // меньше — слишком слабый сигнал, переходим на бо́льший резистор
const float RANGE_HIGH_MV = 2800.0;  // больше — близко к насыщению АЦП, переходим на меньший резистор
int rangeIdx = 1;                    // текущий диапазон (по умолчанию 1 МОм)
// ===================== КАЛИБРОВОЧНАЯ ТАБЛИЦА (всё, что подгоняется, лежит здесь) =====================
// Щупы: иглы длиной 6 мм, шаг 25 мм. Коэффициенты подбираются калибровкой ИМЕННО для этого шага и глубины.
const float V_REF = 3.3;          // реальное напряжение между 3V3 и GND платы, В (измерьте мультиметром)
// Реальные сопротивления опорных резисторов впишите в массив RANGE_R ниже (в Омах, мультиметром).
// Формула: W = a - b * lg(R / 1 МОм) + c * (lg(R / 1 МОм))^2 - TEMP_COEF * (T - 20)
// Породы: 0 сосна, 1 берёза, 2 лиственница
float WOOD_A[3] = { 39.2, 38.0, 41.1 };   // влажность при R = 1 МОм
float WOOD_B[3] = { 7.5, 7.2, 7.8 };      // линейный наклон (декада сопротивления)
float WOOD_C[3] = { 0.0, 0.0, 0.0 };      // квадратичная поправка нелинейности
const float TEMP_COEF = 0.1;                    // поправка, % на градус относительно 20 °C
// =====================================================================================================

// Пороги по напряжению на пине АЦП (в милливольтах, с заводской калибровкой ESP32)
const float MIN_MV   = 2.5;    // ниже (на самом чувствительном диапазоне) — нет контакта или дерево слишком сухое
const float SHORT_MV = 3000.0; // выше — замыкание (R дерева < ~100 кОм); у АЦП ESP32 вблизи 3,1 В насыщение

enum WoodType { PINE = 0, BIRCH = 1, LARCH = 2 };
WoodType currentWood = PINE;

// Переменные фиксации данных
bool hasMeasuredResult = false; 
float fixedMoisture = 0.0;
// ---------- ТЕМПЕРАТУРА (DS18B20, чтение без блокировки) ----------
float tempC = 20.0;                 // последнее корректное значение
bool tempValid = false;             // есть ли рабочий датчик
uint8_t tempFailCount = 0;          // подряд неудачных чтений
bool tempRequested = false;
unsigned long tempRequestAt = 0;
const unsigned long TEMP_CONVERT_MS = 800; // 12 бит: преобразование до 750 мс
String fixedStatusText = "ГОТОВ";

unsigned long btnPressStart = 0;
// Типы объявлены здесь, выше всех функций (иначе Arduino IDE не соберёт прототипы)
struct Note { uint16_t f; uint16_t d; };   // f — частота Гц (0 = пауза), d — длительность мс

// ===================== ЗВУК =====================
// BUZZER_ACTIVE 1 — АКТИВНЫЙ модуль (синий, «high level trigger»): пищит одним тоном, пока на входе HIGH.
//   Подключение: VCC -> 3V3, GND -> GND, I/O (сигнал) -> GPIO25. Сигналы отличаются числом и длиной писков.
// BUZZER_ACTIVE 0 — ПАССИВНАЯ пищалка: «+» -> GPIO25, «-» -> GND, звучат мелодии.
// Звук играет в отдельной задаче и не тормозит прибор.
#define BUZZER_ACTIVE 1
#define BUZZER_PIN 25
#define BUZZER_CH  0

bool soundOn = true;
const Note* sndSeq = nullptr;
uint8_t sndLen = 0, sndIdx = 0;
unsigned long sndNext = 0;
portMUX_TYPE sndMux = portMUX_INITIALIZER_UNLOCKED;

#if BUZZER_ACTIVE
// Активный модуль: частота не важна (1 = «включено», 0 = пауза), различаются ритмом
const Note SND_BOOT[]         = {{1, 80}, {0, 70}, {1, 80}, {0, 70}, {1, 220}};
const Note SND_WOOD_PINE[]    = {{1, 60}};                                              // сосна — 1 писк
const Note SND_WOOD_BIRCH[]   = {{1, 60}, {0, 70}, {1, 60}};                            // берёза — 2 писка
const Note SND_WOOD_LARCH[]   = {{1, 60}, {0, 70}, {1, 60}, {0, 70}, {1, 60}};          // лиственница — 3 писка
const Note SND_MEAS_START[]   = {{1, 40}};
const Note SND_RES_DRY[]      = {{1, 70}, {0, 70}, {1, 70}, {0, 70}, {1, 250}};         // сухое — «пи-пи-пиии»
const Note SND_RES_AIR[]      = {{1, 80}, {0, 80}, {1, 80}};                            // воздушно-сухое — «пи-пи»
const Note SND_RES_WET[]      = {{1, 350}};                                             // сырое — один длинный
const Note SND_RES_SHORT[]    = {{1, 200}, {0, 100}, {1, 200}, {0, 100}, {1, 200}};     // замыкание — три длинных
const Note SND_CONNECT[]      = {{1, 50}, {0, 60}, {1, 50}};
const Note SND_DISCONNECT[]   = {{1, 200}};
const Note SND_MUTE_ON[]      = {{1, 60}};
#else
const Note SND_BOOT[]         = {{523, 90}, {659, 90}, {784, 90}, {1047, 170}};
const Note SND_WOOD_PINE[]    = {{659, 60}, {784, 90}};
const Note SND_WOOD_BIRCH[]   = {{784, 60}, {988, 90}};
const Note SND_WOOD_LARCH[]   = {{988, 60}, {1319, 90}};
const Note SND_MEAS_START[]   = {{880, 45}, {1175, 70}};
const Note SND_RES_DRY[]      = {{1047, 70}, {1319, 70}, {1568, 70}, {2093, 150}};
const Note SND_RES_AIR[]      = {{1175, 80}, {1568, 150}};
const Note SND_RES_WET[]      = {{1568, 70}, {0, 40}, {1568, 70}};
const Note SND_RES_SHORT[]    = {{294, 140}, {0, 50}, {294, 180}};
const Note SND_CONNECT[]      = {{1047, 60}, {1568, 100}};
const Note SND_DISCONNECT[]   = {{1568, 60}, {1047, 100}};
const Note SND_MUTE_ON[]      = {{1047, 70}, {1319, 100}};
#endif

#define PLAY(seq) soundPlay(seq, sizeof(seq) / sizeof(Note))

void buzzerTone(uint16_t f) {
#if BUZZER_ACTIVE
  digitalWrite(BUZZER_PIN, f > 0 ? HIGH : LOW);     // активный модуль: HIGH — пищит
#elif defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWriteTone(BUZZER_PIN, f);
#else
  ledcWriteTone(BUZZER_CH, f);
#endif
}

void soundPlay(const Note* seq, uint8_t n) {
  if (!soundOn) return;
  portENTER_CRITICAL(&sndMux);
  sndSeq = seq; sndLen = n; sndIdx = 0; sndNext = 0;
  portEXIT_CRITICAL(&sndMux);
}

void soundTask(void*) {
  for (;;) {
    unsigned long now = millis();
    int freq = -1;                                   // -1 — ничего менять не надо
    portENTER_CRITICAL(&sndMux);
    if (sndSeq != nullptr && now >= sndNext) {
      if (sndIdx >= sndLen) {
        sndSeq = nullptr;
        freq = 0;                                    // мелодия закончилась — тишина
      } else {
        freq = sndSeq[sndIdx].f;
        sndNext = now + sndSeq[sndIdx].d;
        sndIdx++;
      }
    }
    portEXIT_CRITICAL(&sndMux);
    if (freq >= 0) buzzerTone((uint16_t)freq);
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void buzzerBegin() {
#if BUZZER_ACTIVE
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
#elif defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(BUZZER_PIN, 2000, 10);
#else
  ledcSetup(BUZZER_CH, 2000, 10);
  ledcAttachPin(BUZZER_PIN, BUZZER_CH);
#endif
  buzzerTone(0);
  xTaskCreate(soundTask, "snd", 2048, NULL, 1, NULL);
}

bool isBtnHeld = false;

int statusCode = 0; // 0 нет замера, 2 сухое, 3 воздушно-сухое, 4 сырое, 5 замыкание, 6 поиск

// ---------- BLE ----------
#define SERVICE_UUID   "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
#define DATA_CHAR_UUID "6E400003-B5A3-F393-E0A9-E50E24DCCA9E" // ESP32 -> iPhone (notify)
#define WOOD_CHAR_UUID "6E400002-B5A3-F393-E0A9-E50E24DCCA9E" // iPhone -> ESP32 (write)

BLECharacteristic* dataChar = nullptr;
bool deviceConnected = false;
volatile int pendingWood = -1;       // выбор дерева, пришедший с телефона
unsigned long lastBleSend = 0;

#define CMD_CHAR_UUID  "6E400004-B5A3-F393-E0A9-E50E24DCCA9E" // iPhone -> ESP32 (команда замера)
volatile int pendingCmd = -1;        // 1 = замер 3 с, 2 = АВТО-ЗАЖИМ (непрерывно), 0 = стоп/отпустить
bool appMeasuring = false;           // идёт замер, запущенный из приложения
unsigned long appMeasureUntil = 0;
const unsigned long APP_MEASURE_MS = 3000; // длительность замера из приложения
bool appHold = false;                // авто-зажим из приложения: замер идёт, пока не придёт команда «отпустить»
const unsigned long APP_HOLD_MAX_MS = 120000; // защита: авто-отпускание через 2 минуты
bool measuringNow = false;
volatile bool calibrationCapturePending = false;
volatile bool calibrationStartPending = false;
volatile bool calibrationStopPending = false;
volatile bool calibrationCoefficientsPending = false;
char pendingCalibrationText[96] = {0};
bool appCalibrationMode = false;
float lastResistanceOhm = -1.0f;

// Показывать ли результат (кнопка зажата, результат заморожен или идёт замер из приложения)
bool resultVisible() { return isBtnHeld || hasMeasuredResult || appMeasuring; }

class ServerCB : public BLEServerCallbacks {
  void onConnect(BLEServer*) override { deviceConnected = true; PLAY(SND_CONNECT); }
  void onDisconnect(BLEServer*) override {
    deviceConnected = false;
    PLAY(SND_DISCONNECT);
    pendingCmd = 0; // связь потеряна — отпускаем авто-зажим, результат остаётся на экране
    BLEDevice::startAdvertising(); // снова доступен для подключения
  }
};

class WoodCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    auto v = c->getValue();
    if (v.length() > 0) {
      int w = (int)v[0];
      if (w >= '0' && w <= '2') w -= '0';
      if (w >= 0 && w <= 2) pendingWood = w;
    }
  }
};

class CmdCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    auto v = c->getValue();
    if (v.length() > 0) {
      String message = String(v.c_str());
      if (message.startsWith("A,") || message.startsWith("R,")) {
        portENTER_CRITICAL(&sndMux);
        strlcpy(pendingCalibrationText, message.c_str(), sizeof(pendingCalibrationText));
        calibrationCoefficientsPending = true;
        portEXIT_CRITICAL(&sndMux);
      } else {
        // Приложение отправляет команды 0..2 и 10..12 одним байтом.
        // Дополнительно поддерживаем текстовые команды "10", "11", "12".
        int cmd = -1;
        if (v.length() == 1) {
          cmd = (uint8_t)v[0];
          if (cmd >= '0' && cmd <= '2') cmd -= '0';
        } else {
          cmd = message.toInt();
        }

        if (cmd == 0 || cmd == 1 || cmd == 2) pendingCmd = cmd;
        else if (cmd == 10) calibrationStartPending = true;
        else if (cmd == 11) calibrationCapturePending = true;
        else if (cmd == 12) calibrationStopPending = true;
      }
    }
  }
};

void soundWood() {
  if (currentWood == PINE)       PLAY(SND_WOOD_PINE);
  else if (currentWood == BIRCH) PLAY(SND_WOOD_BIRCH);
  else                           PLAY(SND_WOOD_LARCH);
}

void soundResult() {
  if (statusCode == 2)      PLAY(SND_RES_DRY);
  else if (statusCode == 3) PLAY(SND_RES_AIR);
  else if (statusCode == 4) PLAY(SND_RES_WET);
  else if (statusCode == 5) PLAY(SND_RES_SHORT);
}

void setupBLE() {
  BLEDevice::init("Vlagomer");
  BLEServer* server = BLEDevice::createServer();
  server->setCallbacks(new ServerCB());
  BLEService* service = server->createService(SERVICE_UUID);

  dataChar = service->createCharacteristic(DATA_CHAR_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  dataChar->addDescriptor(new BLE2902());

  BLECharacteristic* woodChar = service->createCharacteristic(WOOD_CHAR_UUID, BLECharacteristic::PROPERTY_WRITE);
  woodChar->setCallbacks(new WoodCB());

  BLECharacteristic* cmdChar = service->createCharacteristic(CMD_CHAR_UUID, BLECharacteristic::PROPERTY_WRITE);
  cmdChar->setCallbacks(new CmdCB());

  service->start();
  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
}

// Формат пакета: "влажность,температура,порода,статус,есть_результат,идёт_замер,авто_зажим"
void sendBLE() {
  if (!deviceConnected || dataChar == nullptr) return;
  char buf[80];
  snprintf(buf, sizeof(buf), "%.1f,%.1f,%d,%d,%d,%d,%d,%.1f",
           fixedMoisture, tempValid ? tempC : -127.0f, (int)currentWood, statusCode,
           resultVisible() ? 1 : 0, measuringNow ? 1 : 0, appHold ? 1 : 0, lastResistanceOhm);
  dataChar->setValue((uint8_t*)buf, strlen(buf));
  dataChar->notify();
}



void sendCalibrationResult(float resistance, float temperatureC) {
  if (!deviceConnected || dataChar == nullptr) return;
  char buf[80];
  snprintf(buf, sizeof(buf), "CAL,%.1f,%.2f,%d", resistance, temperatureC, (int)currentWood);
  dataChar->setValue((uint8_t*)buf, strlen(buf));
  dataChar->notify();
}

void saveCalibrationCoefficients(int wood, float a, float b, float c = 0.0f) {
  if (wood < 0 || wood > 2 || !isfinite(a) || !isfinite(b) || !isfinite(c) ||
      a < -100.0f || a > 150.0f || b < -100.0f || b > 100.0f || c < -50.0f || c > 50.0f) return;
  WOOD_A[wood] = a;
  WOOD_B[wood] = b;
  WOOD_C[wood] = c;
  preferences.begin("wood-settings", false);
  char keyA[8], keyB[8], keyC[8];
  snprintf(keyA, sizeof(keyA), "a%d", wood);
  snprintf(keyB, sizeof(keyB), "b%d", wood);
  snprintf(keyC, sizeof(keyC), "c%d", wood);
  preferences.putFloat(keyA, a);
  preferences.putFloat(keyB, b);
  preferences.putFloat(keyC, c);
  preferences.end();
}

void resetCalibrationCoefficients(int wood) {
  const float DEF_A[3] = { 39.2, 38.0, 41.1 };
  const float DEF_B[3] = { 7.5, 7.2, 7.8 };
  if (wood < 0 || wood > 2) return;
  saveCalibrationCoefficients(wood, DEF_A[wood], DEF_B[wood], 0.0f);
}

void saveWood() {
  preferences.begin("wood-settings", false);
  preferences.putInt("wood_type", (int)currentWood);
  preferences.end();
}

void updateTemperature() {
  unsigned long now = millis();
  if (!tempRequested) {
    sensors.requestTemperatures();   // запуск преобразования, не ждём
    tempRequestAt = now;
    tempRequested = true;
    return;
  }
  if (now - tempRequestAt < TEMP_CONVERT_MS) return;
  tempRequested = false;

  float t = sensors.getTempCByIndex(0);
  // -127 = датчик не отвечает; 85 = значение после включения (преобразование не завершилось)
  bool ok = (t != DEVICE_DISCONNECTED_C) && (t > -40.0) && (t < 80.0);
  if (ok) {
    tempC = t;
    tempValid = true;
    tempFailCount = 0;
  } else {
    if (tempFailCount < 255) tempFailCount++;
    if (tempFailCount >= 3) tempValid = false; // 1–2 сбоя подряд игнорируем (помехи от BLE)
  }
}

void printRus(const char* text, int x, int y) {
  u8g2.setCursor(x, y);
  u8g2.print(text);
}


// Первый установленный диапазон
int firstRange() {
  for (int i = 0; i < 3; i++) if (RANGE_ON[i]) return i;
  return -1;
}

// Следующий установленный диапазон в направлении dir (-1 меньше резистор, +1 больше), либо -1
int stepRange(int idx, int dir) {
  for (int i = idx + dir; i >= 0 && i < 3; i += dir) if (RANGE_ON[i]) return i;
  return -1;
}

// Включить диапазон idx: его резистор идёт на землю, остальные отключены
void selectRange(int idx) {
  if (idx < 0 || idx > 2 || !RANGE_ON[idx]) return;
  for (int i = 0; i < 3; i++) pinMode(RANGE_PIN[i], INPUT);   // высокий импеданс
  pinMode(RANGE_PIN[idx], OUTPUT);
  digitalWrite(RANGE_PIN[idx], LOW);
  rangeIdx = idx;
}

// После переключения ждём, пока конденсатор на GPIO35 успокоится (примерно 5·R·C)
void waitSettle() {
  unsigned long ms = (unsigned long)(5.0 * RANGE_R[rangeIdx] * NODE_C * 1000.0);
  if (ms > 700) ms = 700;
  delay(ms);
}

// Среднее напряжение на GPIO35 в мВ (заводская калибровка АЦП ESP32)
float readMv() {
  long sum = 0;
  for (int i = 0; i < 20; i++) { sum += analogReadMilliVolts(ANALOG_PIN); delay(1); }
  return sum / 20.0;
}

// ===================== КАЛИБРОВКА: ИЗМЕРЕНИЕ ЭТАЛОННОГО ОБРАЗЦА =====================
// Запуск: три быстрых клика кнопкой. Короткий клик — замер образца (около 3 секунд), удержание 1,5 с — выход.
// Каждая точка выводится в Монитор порта (115200) строкой: № ; R_Ом ; T_C ; W_по_формуле_% ; мВ ; диапазон
// Эту таблицу вместе с массой образца (взвешиванием) вносят в таблицу и подбирают коэффициенты a и b.
const int REF_MAX = 40;
float refR[REF_MAX];
float refT[REF_MAX];
int refCount = 0;

// Влажность по формуле из калибровочной таблицы (используется и в основном замере, и в калибровке)
float moistureFromR(float R_ohm, float tComp) {
  int i = (int)currentWood;                       // 0 сосна, 1 берёза, 2 лиственница
  float lg = log10(R_ohm / 1000000.0);
  return WOOD_A[i] - WOOD_B[i] * lg + WOOD_C[i] * lg * lg - TEMP_COEF * (tComp - 20.0);
}

// Одно измерение эталонного образца: 12 отсчётов за ~3 секунды, с автовыбором диапазона, берётся МЕДИАНА
// (она устойчива к выбросам). Возвращает true, если контакт со щупами есть.
bool measureReference(float &R_ohm, float &mv_out) {
  if (firstRange() < 0) return false;
  float rs[12];
  int n = 0;
  float mvLast = 0;
  for (int k = 0; k < 12; k++) {
    updateTemperature();
    float mv = readMv();
    for (int tries = 0; tries < 3; tries++) {
      int nxt = -1;
      if (mv > RANGE_HIGH_MV)     nxt = stepRange(rangeIdx, -1);
      else if (mv < RANGE_LOW_MV) nxt = stepRange(rangeIdx, +1);
      if (nxt < 0) break;
      selectRange(nxt);
      waitSettle();
      mv = readMv();
    }
    mvLast = mv;
    if (mv >= MIN_MV && mv < SHORT_MV) {
      rs[n++] = RANGE_R[rangeIdx] * ((V_REF / (mv / 1000.0)) - 1.0);
    }
    delay(180);
  }
  if (n < 6) return false;                       // слишком мало удачных отсчётов — нет контакта
  for (int i = 1; i < n; i++) {                  // сортировка вставками
    float v = rs[i]; int j = i - 1;
    while (j >= 0 && rs[j] > v) { rs[j + 1] = rs[j]; j--; }
    rs[j + 1] = v;
  }
  R_ohm = rs[n / 2];
  mv_out = mvLast;
  return true;
}

static void calibScreen(const char* line2, const char* line3, int point) {
  char buf[32];
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_t_cyrillic);
  snprintf(buf, sizeof(buf), "КАЛИБРОВКА т.%d", point);
  u8g2.setCursor(0, 11); u8g2.print(buf);
  u8g2.drawLine(0, 15, 127, 15);
  u8g2.setCursor(0, 30); u8g2.print(line2);
  u8g2.setCursor(0, 44); u8g2.print(line3);
  u8g2.setFont(u8g2_font_5x7_t_cyrillic);
  u8g2.setCursor(0, 62); u8g2.print("клик-замер  держи-выход");
  u8g2.sendBuffer();
}

void runCalibration() {
  refCount = 0;
  while (digitalRead(BUTTON_PIN) == LOW) delay(10);       // дождаться, пока отпустят кнопку
  const char* woodName = (currentWood == PINE) ? "сосна" : (currentWood == BIRCH) ? "берёза" : "лиственница";
  Serial.println();
  Serial.printf("# КАЛИБРОВКА, порода: %s (шаг щупов постоянный, глубина и направление волокон одинаковые)\n", woodName);
  Serial.println("# №;R_Ом;T_C;W_по_формуле_%;мВ;диапазон");

  char l2[32], l3[32];
  snprintf(l2, sizeof(l2), "порода: %s", woodName);
  snprintf(l3, sizeof(l3), "воткни щупы");
  calibScreen(l2, l3, refCount + 1);

  unsigned long pressAt = 0;
  bool wasDown = false;
  while (true) {
    updateTemperature();
    bool down = (digitalRead(BUTTON_PIN) == LOW);
    if (down && !wasDown) pressAt = millis();
    if (down && wasDown && millis() - pressAt > 1500) break;            // удержание — выход
    if (!down && wasDown) {                                              // кнопку отпустили
      if (millis() - pressAt < 1000) {                                   // короткий клик — замер
        calibScreen("ЗАМЕР...", "не двигай щупы", refCount + 1);
        PLAY(SND_MEAS_START);
        float R, mv;
        if (measureReference(R, mv) && refCount < REF_MAX) {
          float tC = tempValid ? tempC : 20.0;
          float w = moistureFromR(R, tC);
          refR[refCount] = R; refT[refCount] = tC; refCount++;
          Serial.printf("%d;%.0f;%.1f;%.1f;%.1f;%s\n", refCount, R, tC, w, mv, RANGE_NAME[rangeIdx]);
          if (R >= 1000000.0) snprintf(l2, sizeof(l2), "R=%.2f МОм", R / 1000000.0);
          else                snprintf(l2, sizeof(l2), "R=%.0f кОм", R / 1000.0);
          snprintf(l3, sizeof(l3), "W=%.1f%% T=%.1f", w, tC);
          calibScreen(l2, l3, refCount + 1);
          PLAY(SND_RES_AIR);
        } else {
          snprintf(l2, sizeof(l2), "нет контакта");
          snprintf(l3, sizeof(l3), "проверь щупы");
          calibScreen(l2, l3, refCount + 1);
          PLAY(SND_RES_SHORT);
        }
      }
    }
    wasDown = down;
    delay(20);
  }
  while (digitalRead(BUTTON_PIN) == LOW) delay(10);
  Serial.printf("# конец калибровки: точек %d\n", refCount);
  PLAY(SND_MUTE_ON);
}

void setup() {
  Serial.begin(115200);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  analogSetPinAttenuation(ANALOG_PIN, ADC_11db); // диапазон входа ~0–3,1 В
  
  u8g2.begin();
  u8g2.enableUTF8Print(); 
  buzzerBegin();
  int initialRange = firstRange();
  if (initialRange < 0) {
    Serial.println("ОШИБКА: не включён ни один опорный резистор. Проверьте HAVE_100K/HAVE_1M/HAVE_10M.");
  } else {
    selectRange(initialRange);
  }
  sensors.begin();
  sensors.setWaitForConversion(false); // не блокируем loop на время преобразования
  setupBLE();
  
  preferences.begin("wood-settings", false);
  int savedWood = preferences.getInt("wood_type", 0);
  currentWood = (WoodType)savedWood;
  soundOn = preferences.getBool("sound", true);
  for (int i = 0; i < 3; i++) {
    char keyA[8], keyB[8], keyC[8];
    snprintf(keyA, sizeof(keyA), "a%d", i);
    snprintf(keyB, sizeof(keyB), "b%d", i);
    snprintf(keyC, sizeof(keyC), "c%d", i);
    WOOD_A[i] = preferences.getFloat(keyA, WOOD_A[i]);
    WOOD_B[i] = preferences.getFloat(keyB, WOOD_B[i]);
    WOOD_C[i] = preferences.getFloat(keyC, WOOD_C[i]);
  }
  if (digitalRead(BUTTON_PIN) == LOW) {            // кнопка зажата при включении — звук вкл/выкл
    soundOn = !soundOn;
    preferences.putBool("sound", soundOn);
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_6x12_t_cyrillic);
    u8g2.setCursor(soundOn ? 36 : 30, 36);
    u8g2.print(soundOn ? "ЗВУК ВКЛ" : "ЗВУК ВЫКЛ");
    u8g2.sendBuffer();
    if (soundOn) PLAY(SND_MUTE_ON);
    delay(900);
    while (digitalRead(BUTTON_PIN) == LOW) delay(10);
  }
  preferences.end();
  u8g2.setBusClock(400000);
  
  u8g2.clearBuffer();
  u8g2.drawFrame(0, 0, 128, 64);
  u8g2.setFont(u8g2_font_5x7_t_cyrillic); 
  printRus("ВЛАГОМЕР", 40, 26); 
  printRus("ДЕРЕВА v2.6", 32, 46);
  u8g2.sendBuffer();
  PLAY(SND_BOOT);
  delay(1200);
}

void loop() {
  if (calibrationStartPending) {
    calibrationStartPending = false;
    appCalibrationMode = true;
    appMeasuring = false;
    appHold = false;
    isBtnHeld = false;
    hasMeasuredResult = false;
    lastResistanceOhm = -1.0f;
  }
  if (calibrationStopPending) {
    calibrationStopPending = false;
    appCalibrationMode = false;
  }
  if (calibrationCapturePending && appCalibrationMode) {
    calibrationCapturePending = false;
    float rCal = 0.0f, mvCal = 0.0f;
    if (measureReference(rCal, mvCal)) {
      lastResistanceOhm = rCal;
      sendCalibrationResult(rCal, tempValid ? tempC : 20.0f);
    } else {
      sendCalibrationResult(-1.0f, tempValid ? tempC : 20.0f);
    }
  }
  if (calibrationCoefficientsPending) {
    char command[96];
    portENTER_CRITICAL(&sndMux);
    strlcpy(command, pendingCalibrationText, sizeof(command));
    calibrationCoefficientsPending = false;
    portEXIT_CRITICAL(&sndMux);
    int w = -1; float a = 0.0f, b = 0.0f, c = 0.0f;
    if (sscanf(command, "A,%d,%f,%f,%f", &w, &a, &b, &c) == 4) {
      saveCalibrationCoefficients(w, a, b, c);
    } else if (sscanf(command, "A,%d,%f,%f", &w, &a, &b) == 3) {
      saveCalibrationCoefficients(w, a, b, 0.0f);
    } else if (sscanf(command, "R,%d", &w) == 1) {
      resetCalibrationCoefficients(w);
    }
  }

  // Выбор дерева из приложения
  if (pendingWood >= 0) {
    currentWood = (WoodType)pendingWood;
    pendingWood = -1;
    saveWood();
    soundWood();
    hasMeasuredResult = false;
    isBtnHeld = false;
    appMeasuring = false;
    appHold = false;
    statusCode = 0;
    lastBleSend = 0; // сразу отправить обновление
  }

  // Команда замера из приложения
  if (pendingCmd >= 0) {
    int cmd = pendingCmd;
    pendingCmd = -1;
    if (cmd == 1) {
      // Замер на 3 секунды
      appHold = false;
      appMeasuring = true;
      appMeasureUntil = millis() + APP_MEASURE_MS;
      hasMeasuredResult = false;
      isBtnHeld = false;
      lastBleSend = 0;
    } else if (cmd == 2) {
      // АВТО-ЗАЖИМ: как будто держишь кнопку на приборе, пока не придёт «отпустить»
      appHold = true;
      appMeasuring = true;
      appMeasureUntil = millis() + APP_HOLD_MAX_MS;
      hasMeasuredResult = false;
      isBtnHeld = false;
      lastBleSend = 0;
    } else if (appMeasuring) {
      // Отпустить: результат замораживается на экране
      soundResult();
      appMeasuring = false;
      appHold = false;
      hasMeasuredResult = true;
      lastBleSend = 0;
    }
  }
  // Время замера из приложения вышло — фиксируем результат
  if (appMeasuring && millis() >= appMeasureUntil) {
    soundResult();
    appMeasuring = false;
    appHold = false;
    hasMeasuredResult = true;
  }

  updateTemperature();

  int btnState = digitalRead(BUTTON_PIN);
  
  // Логика кнопки: Фиксируем момент нажатия
  if (btnState == LOW && btnPressStart == 0) {
    btnPressStart = millis();
    isBtnHeld = false;
  }
  
  // Проверяем, удерживается ли кнопка (дольше 400 мс)
  if (btnState == LOW && btnPressStart > 0 && (millis() - btnPressStart > 400)) {
    if (!isBtnHeld) PLAY(SND_MEAS_START);
    isBtnHeld = true; // Кнопка зажата — активируем непрерывное измерение
  }
  
  // Кнопку отпустили
  if (btnState == HIGH && btnPressStart > 0) {
    unsigned long pressDuration = millis() - btnPressStart;
    btnPressStart = 0; // Сброс таймера
    
    if (!isBtnHeld && pressDuration > 50 && !appCalibrationMode) {
      // 1. КОРОТКИЙ КЛИК — ПРОСТОЕ ПЕРЕКЛЮЧЕНИЕ ДЕРЕВА
      if (currentWood == PINE) currentWood = BIRCH;
      else if (currentWood == BIRCH) currentWood = LARCH;
      else currentWood = PINE;
      
      saveWood();
      soundWood();
      
      appMeasuring = false;
      appHold = false;
      hasMeasuredResult = false; // Сбрасываем старый экран

      // Три быстрых клика подряд = режим калибровки (порода после трёх кликов возвращается на прежнюю)
      unsigned long nowClick = millis();
      if (nowClick - lastClickAt > 1200) clickCount = 0;
      clickCount++;
      lastClickAt = nowClick;
      if (clickCount >= 3) {
        clickCount = 0;
        appHold = false;
        runCalibration();
        btnPressStart = 0;
        isBtnHeld = false;
        hasMeasuredResult = false;
        lastClickAt = 0;
      }

    } else if (isBtnHeld) {
      // Кнопку долго держали и отпустили — результат остался «заморожен»
      soundResult();
      hasMeasuredResult = true;
      isBtnHeld = false;
    }
  }

  // --- РЕЖИМ АКТИВНОГО ЗАМЕРА (Пока кнопка зажата пальцем) ---
  measuringNow = !appCalibrationMode && ((isBtnHeld && btnState == LOW) || appMeasuring);
  if (measuringNow) {
    fixedStatusText = "ИЗМЕРЕНИЕ...";
    
    // Температура для компенсации (без датчика компенсация не применяется)
    float tComp = tempValid ? tempC : 20.0;

    // Чтение АЦП в милливольтах. Если установлено несколько резисторов — выбираем диапазон сами:
    // сигнал слабый (сухое дерево) — берём резистор побольше, близок к насыщению — поменьше
    float mv = readMv();
    for (int tries = 0; tries < 3; tries++) {
      int nxt = -1;
      if (mv > RANGE_HIGH_MV)     nxt = stepRange(rangeIdx, -1);
      else if (mv < RANGE_LOW_MV) nxt = stepRange(rangeIdx, +1);
      if (nxt < 0) break;                 // другого диапазона нет — остаёмся на этом
      selectRange(nxt);
      waitSettle();
      mv = readMv();
    }
    const float R_REF = RANGE_R[rangeIdx];   // опорный резистор текущего диапазона

    // Отладка для калибровки: открой Монитор порта (115200), раз в 250 мс видно мВ и сопротивление
    static unsigned long lastDbg = 0;
    if (millis() - lastDbg >= 250) {
      lastDbg = millis();
      float vDbg = mv / 1000.0;
      float rDbg = (vDbg > 0.0005) ? R_REF * ((V_REF / vDbg) - 1.0) : -1.0;
      Serial.printf("диапазон=%s  mV=%.1f  R_wood=%.0f Ом  T=%.1f\n", RANGE_NAME[rangeIdx], mv, rDbg, tempValid ? tempC : -127.0f);
    }

    // Расчет влажности
    if (mv >= MIN_MV && mv < SHORT_MV) {
      float vOut = mv / 1000.0; // В
      float R_wood = R_REF * ((V_REF / vOut) - 1.0);
      lastResistanceOhm = R_wood;

      fixedMoisture = moistureFromR(R_wood, tComp);   // формула и коэффициенты — в калибровочной таблице
      

      if (fixedMoisture < 7.0) fixedMoisture = 7.0;
      if (fixedMoisture > 35.0) fixedMoisture = 35.0;

      if (fixedMoisture < 12.0)       { fixedStatusText = "СУХОЕ";    statusCode = 2; }
      else if (fixedMoisture <= 20.0) { fixedStatusText = "ВОЗД-СУХ"; statusCode = 3; }
      else                            { fixedStatusText = "СЫРОЕ!";   statusCode = 4; }
    } 
    else if (mv >= SHORT_MV) {
      lastResistanceOhm = -1.0f;
      fixedMoisture = 35.0;
      fixedStatusText = "ЗАМЫКАНИЕ";
      statusCode = 5;
    } 
    else {
      lastResistanceOhm = -1.0f;
      fixedMoisture = 0.0;
      fixedStatusText = "ПОИСК...";
      statusCode = 6;
    }
  }

  // --- ОТПРАВКА ДАННЫХ В ПРИЛОЖЕНИЕ (каждые 250 мс) ---
  if (millis() - lastBleSend >= 250) {
    lastBleSend = millis();
    sendBLE();
  }

  // --- ОТРИСОВКА ИНТЕРФЕЙСА ПРИБОРА ---
  u8g2.clearBuffer(); 

  // Верхняя строка: выбранное дерево
  u8g2.setFont(u8g2_font_6x12_t_cyrillic); 
  u8g2.setCursor(0, 11);
  u8g2.print("ДЕРЕВО: ");
  if (currentWood == PINE)       u8g2.print("СОСНА");
  else if (currentWood == BIRCH) u8g2.print("БЕРЕЗА");
  else if (currentWood == LARCH) u8g2.print("ЛИСТВЕННИЦА");
  u8g2.drawLine(0, 15, 102, 15); 

  // Вывод температуры компенсации
  u8g2.setCursor(0, 28);
  u8g2.print("Т-комп: ");
  if (tempValid) {
    u8g2.print(tempC, 1);
    u8g2.print(" C");
  } else {
    u8g2.print("ОШИБКА");
  }

  // Текущий диапазон (виден при замере)
  if (resultVisible()) {
    u8g2.setFont(u8g2_font_4x6_tr);
    u8g2.setCursor(88, 26);
    u8g2.print(RANGE_NAME[rangeIdx]);
  }

  // Вывод влажности крупным жирным шрифтом
  u8g2.setFont(u8g2_font_inb19_mn); 
  u8g2.setCursor(0, 51);
  
  // Показываем цифры либо во время удержания кнопки, либо если есть сохраненный Hold-результат
  if (resultVisible() && fixedStatusText != "ПОИСК...") {
    u8g2.print(fixedMoisture, 1);
    u8g2.setFont(u8g2_font_6x12_t_cyrillic); 
    u8g2.print(" %");
  } else {
    u8g2.print("--.-");
    u8g2.setFont(u8g2_font_6x12_t_cyrillic);
    u8g2.print(" %");
  }

  // Вывод статуса
  u8g2.setFont(u8g2_font_6x12_t_cyrillic);
  u8g2.setCursor(0, 63);
  u8g2.print("СТАТУС: ");
  if (resultVisible()) {
    u8g2.print(fixedStatusText);
  } else {
    u8g2.print("ЗАЖМИ ДЛЯ ЗАМЕРА"); // Понятная подсказка на экране
  }

  // Шкала-бар справа
  u8g2.setFont(u8g2_font_4x6_tn); 
  u8g2.setCursor(104, 6);  u8g2.print("35"); 
  u8g2.setCursor(104, 34); u8g2.print("20"); 
  u8g2.setCursor(108, 62); u8g2.print("7");  
  u8g2.drawLine(112, 0, 113, 0);   
  u8g2.drawLine(112, 32, 113, 32); 
  u8g2.drawLine(112, 63, 113, 63); 

  // Индикатор Bluetooth: закрашенный круг — телефон подключён, пустой — нет
  if (deviceConnected) u8g2.drawDisc(108, 22, 3);
  else                 u8g2.drawCircle(108, 22, 3);

  u8g2.drawFrame(114, 0, 14, 64); 
  
  if (resultVisible() && fixedMoisture > 7.0 && fixedStatusText != "ПОИСК...") {
    int barHeight = map((int)fixedMoisture, 7, 35, 0, 60);
    u8g2.drawBox(116, 62 - barHeight, 10, barHeight);
  }

  u8g2.sendBuffer(); 
  delay(20);
}
