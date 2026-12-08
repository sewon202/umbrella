/*
  Umbrella Locker — Arduino UNO R4 WiFi (슬롯 1·2)

  문은 "명령"으로만 열린다 (웹앱 대여/반납 → Firestore `commands`).
    open         대여. IR로 우산이 사라지면 잠시 후 자동 닫힘
    open_return  반납. 1번은 IR만, 2번은 RFID와 IR이 같이 보이면 잠시 후 자동 닫힘
  보드는 진행 상황을 `device_events` 로 올리고(open / rfid / return_ok / auto_close…)
  웹앱은 그 이벤트를 보고 문 닫힘 애니메이션·화면 전환을 맞춘다.

  통신 (유선이 우선)
    1) USB 브리지 : PC `npm run bridge:firebase` → 시리얼 PING / OPEN / OPEN_RETURN
    2) WiFi       : Firebase Auth + Firestore REST 직접 폴링 (PC 불필요)

  시리얼 프로토콜 (9600, 줄 단위)
    PC → MCU : PING | OPEN <slot> | OPEN_RETURN <slot>
    MCU → PC : PONG | ACK/DONE OPEN[_RETURN] <slot> | ERR …
               EVENT RFID <slot> <uid> | EVENT RETURN_OK <slot> | EVENT SERVO <slot> <action>

  핀: RFID1 SS D8 / RST D7, RFID2 SS D10 / RST D9, Servo1 D6 / Servo2 D5, IR1 D2 / IR2 D3
      SPI 공용: SCK D13, MOSI D11, MISO D12. 전원은 두 모듈 모두 3.3V 이다. 5V에 물리면 안 된다.
      슬롯1 = 모터2·RFID1·IR2, 슬롯2 = 모터1·RFID2·IR1.
      두 SS를 먼저 HIGH로 끈 다음 하나씩 초기화한다. SS가 HIGH인 칩은 MISO를 놓는다.
      서보는 라이브러리를 쓰지 않는다. UNO R4 Servo는 D5·D6이 타이머를 나눠
      슬롯 1을 움직이면 슬롯 2 펄스도 같이 바뀐다. 움직이는 동안 그 핀에 펄스를 보내고,
      닫힌 각도(140°)인 문만 20ms마다 그 각도를 유지한다. 열린 문은 힘을 주지 않는다.
      RFID 둘 다 매 루프 읽는다. 부팅 때 한 번 초기화하고 안테나는 켜 둔다.
      두 칸 모두 RFID와 IR이 같이 보여야 우산으로 본다.
      읽을 때마다 리셋하면 카드가 사라진다. 설정 레지스터가 바뀐 칩(전압 강하 리셋)만 다시 초기화한다.
      RGB 모듈: R=A1, G=A2, B=A3 (아날로그, V=5V 공통양극).
      부팅~Wi-Fi 연결 중에만 무지개. 연결 시도가 끝나면 끔.
  업로드 전 WIFI_* 와 STATION_CODE 를 현장 값으로 바꾸세요.
  FB_API_KEY 는 보드 전용 API 키 (웹 Browser key 와 다름, 리퍼러 제한 없음).
  DEVICE_PASS 는 Firebase Auth(device@…) 비밀번호와 같게.
*/

#include <SPI.h>
#define MFRC522_SPICLOCK (1000000u) // UNO R4는 4MHz에서 RC522 응답이 깨진다.
#include <MFRC522.h>
#include <WiFiS3.h>
#include <WiFiSSLClient.h>

// ========== 사용자 설정 ==========
const char* WIFI_SSID    = "ASCEE";
const char* WIFI_PASS    = "a028287138";
const char* FB_API_KEY   = "AIzaSyAEBkaVsNmojtkwePnQMISElzPNK4nY1ZE";
const char* FB_PROJECT   = "umbrella-c8cf0";
const char* DEVICE_EMAIL = "device@umbrella.local";
const char* DEVICE_PASS  = "device-change-me";
const char* STATION_CODE = "A1";   // 웹앱 STATIONS 중 live 거점 (형남공학관 2층 입구 · QR A7482)
const bool  ENABLE_SERVO = true;
const bool  ENABLE_WIFI  = true;   // false → USB 브리지만
// =================================

const uint8_t SS_PINS[2]    = { 8, 10 }; // 슬롯1=RFID1(D8), 슬롯2=RFID2(D10). 기본 SS(10)를 둘 다 쓰면 MISO가 겹친다.
const uint8_t RST_PINS[2]   = { 7, 9 };  // 슬롯1=RFID1(D7), 슬롯2=RFID2(D9)
// 생성 시부터 핀을 고정한다. 기본 생성자는 둘 다 SS=10 이라 한쪽 초기화 중 다른 칩이 MISO를 민다.
MFRC522 rfidDev[2] = {
  { SS_PINS[0], RST_PINS[0] },
  { SS_PINS[1], RST_PINS[1] }
};
const uint8_t IR_PINS[2]    = { 3, 2 };  // 슬롯1=IR2, 슬롯2=IR1
const uint8_t SERVO_PINS[2] = { 5, 6 };  // 슬롯1=모터2(D5), 슬롯2=모터1(D6)
// RGB 모듈. V=5V 공통양극이라 핀이 LOW일 때 켜진다. A1~A3는 PWM 핀이 아니라 부팅 중에만 소프트웨어로 밝기를 만든다.
const uint8_t RGB_R = A1;
const uint8_t RGB_G = A2;
const uint8_t RGB_B = A3;
bool rgbBootActive = false;
unsigned long rgbBootStart = 0;
const bool IR_ACTIVE_LOW = true;

// 180 끝단은 되돌아올 때 모터가 멈추는 경우가 있다.
// 각도가 커지면 반시계. 슬롯1·슬롯2 닫힘 140. 열림은 둘 다 0.
const int DOOR_CLOSED_DEG   = 140;
const int DOOR_CLOSED_DEG_2 = 140;
const int DOOR_OPEN_DEG     = 0;
const unsigned long IR_HOLD_MS           = 350;    // 반납: 태그 후 IR 연속 감지
const unsigned long RFID_LEAVE_MS        = 350;    // IR이 이 시간 비어야 재운 카드 UID를 잊는다
const unsigned long IR_GONE_STABLE_MS    = 250;    // 대여: IR 연속 미감지
const unsigned long OPEN_PRESENT_WAIT_MS = 700;    // 대여: 처음부터 비어 있으면 꺼냄 감지로 전환
const unsigned long AUTO_CLOSE_DELAY_MS  = 300;    // 대여: 우산을 꺼낸 뒤 닫기까지
const unsigned long RETURN_CLOSE_DELAY_MS = 1500;  // 반납: 인식 후 손을 빼고 나서 닫기
const unsigned long OPEN_MAX_MS          = 25000;  // 안전: 강제 닫힘
const int DOOR_STEP_DEG                   = 1;
const unsigned long DOOR_STEP_MS          = 12;    // 140도 ≈ 1.68초. 프레임마다 1도만 움직인다.
const int DOOR_TRAVEL_DEG                 = DOOR_CLOSED_DEG > DOOR_OPEN_DEG
                                              ? DOOR_CLOSED_DEG - DOOR_OPEN_DEG
                                              : DOOR_OPEN_DEG - DOOR_CLOSED_DEG;
const unsigned long SERVO_SWEEP_MS        = (DOOR_TRAVEL_DEG / DOOR_STEP_DEG) * DOOR_STEP_MS;
const unsigned long IR_REPORT_MIN_MS     = 15;     // IR 엣지 디바운스
const unsigned long RFID_MISS_MS         = 600;    // 카드가 떨어진 뒤 미인식으로 바꾸는 시간
const uint8_t RFID_MISS_COUNT            = 8;      // 연속으로 놓친 횟수. 통신이 느리면 3번만으로도 600ms가 차서, 있는 카드를 떨어진 것으로 지운다.
const unsigned long SENSE_RFID_MS        = 15000;  // 장치 테스트: 카드 대기
const unsigned long WIFI_RETRY_MS        = 10000;  // 다시 연결을 시도하기 전 쉬는 시간
const unsigned long WIFI_JOIN_MS         = 12000;  // 한 번의 연결 시도를 기다리는 시간
const unsigned long WIRED_TIMEOUT_MS     = 5000;
const unsigned long TOKEN_REFRESH_MS     = 50UL * 60UL * 1000UL;
// 이보다 오래된 문 명령은 슬롯이 섞여 다시 열리지 않게, 모터를 움직이지 않고 done 만 한다.
const unsigned long CMD_MAX_AGE_S        = 20UL;
const int HTTP_BODY_MAX = 6000;

enum DoorState : uint8_t {
  DOOR_IDLE = 0,
  RENT_WAIT_PRESENT,  // 대여: 우산이 보이는지 확인
  RENT_WAIT_GONE,     // 대여: 우산이 사라질 때까지
  RENT_WAIT_DELAY,    // 대여: 사라진 뒤 닫기 전 대기
  RET_WAIT_DETECT,    // 반납: RFID + IR
  RET_WAIT_DELAY,     // 반납: 인식 후 닫기 전 대기
};

struct Slot {
  uint8_t id = 0;
  int angle = DOOR_CLOSED_DEG;
  DoorState door = DOOR_IDLE;
  unsigned long stateAt = 0;   // 현재 상태 진입 시각
  unsigned long openedAt = 0;  // 문 연 시각 (OPEN_MAX)
  unsigned long irSince = 0;   // IR 연속 감지/미감지 시작
  bool rfidOk = false;
  bool senseRfid = false;      // device 테스트: 카드 대기 중
  unsigned long senseRfidAt = 0;
  String cmd;                  // 문을 연 명령 id (이벤트에 첨부)
};

Slot slots[2];
WiFiSSLClient ssl;

bool wiredMode = false;
unsigned long lastPingMs = 0;
unsigned long lastPollMs = 0;
unsigned long lastPresenceMs = 0;
unsigned long lastPresenceTryMs = 0;
unsigned long lastIrReportMs = 0;
unsigned long lastHbFailLogMs = 0;
unsigned long lastPollFailLogMs = 0;
unsigned long lastWifiTryMs = 0;
bool wifiJoining = false;
bool wifiLost = false;
unsigned long wifiJoinAt = 0;
unsigned long dnsFailAt = 0;
unsigned long tokenAtMs = 0;
String idToken;
int lastHttpStatus = 0;
String serialBuf;
String seenCmd[8];
uint8_t seenCmdPos = 0;

bool commandAlreadyRan(const String& id) {
  for (uint8_t i = 0; i < 8; i++) {
    if (seenCmd[i] == id) return true;
  }
  return false;
}

void rememberCommand(const String& id) {
  seenCmd[seenCmdPos] = id;
  seenCmdPos = (seenCmdPos + 1) % 8;
}

/** 같은 실패 로그는 10초에 한 번. Wi-Fi가 끊긴 동안 매 루프 찍으면 9600bps 시리얼이 루프를 늦춘다. */
void logThrottled(const char* msg, unsigned long& lastAt) {
  if (lastAt && millis() - lastAt < 10000UL) return;
  lastAt = millis();
  Serial.println(msg);
}
bool netReadyOnce = false;
bool lastIr1 = false;
bool lastIr2 = false;
bool irEdgeInit = false;
bool presenceDirty = false;  // IR·RFID 변화 → 다음 여유 때 presence PATCH
String rfidSeen[2];
unsigned long rfidMissSince[2] = { 0, 0 };
uint8_t rfidMisses[2] = { 0, 0 };

// HTTP Date / NTP 로 맞춘 UTC 시계 (이벤트 created_at)
// 둘 다 초 단위라 "그 초의 0ms"는 실제 시각보다 늦거나 같다. 받을 때마다 0ms로 다시 맞추면
// 최대 1초 늦고 응답마다 앞뒤로 흔들려 created_at 순서가 뒤집힌다. 웹은 문 시작 이벤트의
// created_at 으로 화면 문을 모터에 맞추므로, 하한보다 늦을 때만 올리고 그 사이는 millis 로 잇는다.
// 보드는 수정 없이 내부 발진기로 돈다(약 ±1%, 나쁠 때 ±2%). 빠르면 하한과의 간격이 계속 커지므로
// 그 증가 속도만큼만 시계를 늦춘다. 시각을 한꺼번에 되돌리지는 않아 이벤트 순서가 유지된다.
bool clockSet = false;
uint64_t clockAnchorEpochMs = 0;
unsigned long clockAnchorMs = 0;
unsigned long clockSlowMsPerSec = 0;  // 장치 1초마다 이 밀리초만큼 천천히 간다. 0..40
unsigned long clockWindowAt = 0;
unsigned long clockSlackMin = 0xFFFFFFFFUL;
uint8_t clockWindowN = 0;
bool clockHavePrev = false;
long clockSlackPrev = 0;

// ---------- 시계 ----------
uint64_t clockNowMs() {
  const unsigned long d = millis() - clockAnchorMs;
  unsigned long slow = 0;
  if (clockSlowMsPerSec) {
    slow = (unsigned long)(((uint64_t)d * clockSlowMsPerSec) / 1000ULL);
    if (slow > d) slow = d;
  }
  return clockAnchorEpochMs + (d - slow);
}

void anchorClock(uint64_t epochMs) {
  clockAnchorEpochMs = epochMs;
  clockAnchorMs = millis();
  clockSet = true;
  clockSlowMsPerSec = 0;
  clockWindowAt = clockAnchorMs;
  clockSlackMin = 0xFFFFFFFFUL;
  clockWindowN = 0;
  clockHavePrev = false;
}

void setClockSlew(unsigned long perSec) {
  if (perSec > 40UL) perSec = 40UL;
  if (perSec == clockSlowMsPerSec) return;
  if (clockSet) {
    const uint64_t now = clockNowMs();
    clockAnchorEpochMs = now;
    clockAnchorMs = millis();
  }
  clockSlowMsPerSec = perSec;
}

/** epochSec 초가 이미 시작됐다는 것만 안다(HTTP Date, NTP). */
void noteClockSec(unsigned long epochSec) {
  if (epochSec <= 1700000000UL) return;
  const uint64_t low = (uint64_t)epochSec * 1000ULL;
  if (!clockSet) { anchorClock(low); return; }
  const uint64_t cur = clockNowMs();
  // 하한보다 늦거나, 지연을 넉넉히 쳐도 5초 넘게 앞서면(잘못 맞춰짐) 그 하한으로 맞춘다
  if (low > cur || cur - low > 5000ULL) { anchorClock(low); return; }
  const unsigned long slack = (unsigned long)(cur - low);
  if (slack < clockSlackMin) clockSlackMin = slack;
  if (clockWindowN < 255) clockWindowN++;
  if (millis() - clockWindowAt < 10000UL) return;
  if (clockWindowN >= 8 && clockHavePrev) {
    // 통신 지연은 두 구간의 최소 간격에서 빠진다. 간격이 커지면 발진기가 빠른 것이다.
    // 한 구간만 어긋나도 속도를 크게 내리지 않는다. 내리면 빠른 발진기에서 시각이 계속 앞선다.
    const long gain = (long)clockSlackMin - clockSlackPrev;
    const long crystal = gain + (long)clockSlowMsPerSec * 10L;
    long want = (long)clockSlowMsPerSec;
    if (crystal > 80) want = crystal / 10;
    else if (crystal < -80) want = (long)clockSlowMsPerSec + crystal / 10;
    if (want < 0) want = 0;
    if (want > 40) want = 40;
    if (clockSlackMin > 500UL && want < (long)clockSlowMsPerSec) want = (long)clockSlowMsPerSec;
    const long slew = (long)clockSlowMsPerSec;
    if (want > slew + 10) want = slew + 10;
    if (want < slew - 4) want = slew - 4;
    setClockSlew((unsigned long)want);
  }
  if (clockWindowN >= 8) {
    clockSlackPrev = (long)clockSlackMin;
    clockHavePrev = true;
  }
  clockWindowAt = millis();
  clockSlackMin = 0xFFFFFFFFUL;
  clockWindowN = 0;
}

unsigned long nowEpochSec() {
  if (!clockSet) noteClockSec(WiFi.getTime());
  if (!clockSet) return 0;
  return (unsigned long)(clockNowMs() / 1000);
}

String epochMsString() {
  if (!nowEpochSec()) return "0";  // 시계가 없으면 nowEpochSec가 NTP로 맞춰 본다
  const uint64_t ms = clockNowMs();
  char tail[4];
  snprintf(tail, sizeof tail, "%03u", (unsigned)(ms % 1000));
  return String((unsigned long)(ms / 1000)) + tail;
}

/** "Tue, 04 Nov 2026 03:12:45 GMT" → UTC epoch 초 (실패 0) */
unsigned long parseHttpDate(String v) {
  int comma = v.indexOf(',');
  if (comma >= 0) v = v.substring(comma + 1);
  v.trim();
  int d, y, hh, mm, ss;
  char mon[4] = { 0 };
  if (sscanf(v.c_str(), "%d %3s %d %d:%d:%d", &d, mon, &y, &hh, &mm, &ss) != 6) return 0;
  const char* names = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char* p = strstr(names, mon);
  if (!p) return 0;
  int m = (p - names) / 3 + 1;
  y -= m <= 2;                                    // days_from_civil (H. Hinnant)
  long era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  long days = era * 146097 + (long)doe - 719468;
  return (unsigned long)days * 86400UL + (unsigned long)hh * 3600UL + mm * 60UL + ss;
}

// ---------- 하드웨어 ----------
bool irPresent(const Slot& s) {
  int v = digitalRead(IR_PINS[s.id - 1]);
  return IR_ACTIVE_LOW ? (v == LOW) : (v == HIGH);
}

// 등록된 우산 코드. 콜론 없는 대문자 16진수. DB config/umbrella_tags 의 uids.
const uint8_t TAG_MAX = 24;
const uint8_t TAG_LEN = 21;
char tagReg[TAG_MAX][TAG_LEN];
uint8_t tagRegN = 0;
bool tagRegLoaded = false;
unsigned long tagRegAt = 0;
bool rfidLatched[2] = { false, false };
unsigned long rfidLeaveSince[2] = { 0, 0 };

void normalizeUid(const String& in, char* out, size_t n) {
  size_t j = 0;
  for (unsigned i = 0; i < in.length() && j + 1 < n; i++) {
    char c = in[i];
    if (c == ':' || c == '-' || c == ' ') continue;
    if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 'A');
    if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) continue;
    out[j++] = c;
  }
  out[j] = 0;
}

bool tagRegistered(const String& uid) {
  char key[TAG_LEN];
  normalizeUid(uid, key, sizeof key);
  if (!key[0]) return false;
  for (uint8_t i = 0; i < tagRegN; i++) {
    if (strcmp(tagReg[i], key) == 0) return true;
  }
  return false;
}

/** 우산은 등록된 RFID와 IR이 동시에 있을 때만. */
bool umbrellaHere(const Slot& s) {
  const String& uid = rfidSeen[s.id - 1];
  return irPresent(s) && uid.length() > 0 && tagRegistered(uid);
}

Slot* slotByNo(int n) {
  return (n == 1 || n == 2) ? &slots[n - 1] : nullptr;
}

/** 두 SS를 먼저 끈다. LOW인 SS가 하나라도 있으면 그 칩이 MISO를 잡고 다른 칩 응답이 깨진다. */
void ssAllHigh() {
  for (uint8_t i = 0; i < 2; i++) {
    pinMode(SS_PINS[i], OUTPUT);
    digitalWrite(SS_PINS[i], HIGH);
  }
}

void resetHold(uint8_t index) {
  pinMode(RST_PINS[index], OUTPUT);
  digitalWrite(RST_PINS[index], LOW);
}

void resetRelease(uint8_t index) {
  pinMode(RST_PINS[index], OUTPUT);
  digitalWrite(RST_PINS[index], LOW);
  delayMicroseconds(2);
  digitalWrite(RST_PINS[index], HIGH);
  delay(50);
}

/** 아직 초기화하지 않은 칩만 리셋에 둔다. 이미 깨운 칩을 다시 리셋하면 설정이 지워진다. */
byte initReader(uint8_t index, bool holdOther) {
  ssAllHigh();
  if (holdOther) resetHold(index ^ 1);
  resetRelease(index);
  ssAllHigh();
  rfidDev[index].PCD_Init(SS_PINS[index], RST_PINS[index]);
  pinMode(RST_PINS[index], OUTPUT);
  digitalWrite(RST_PINS[index], HIGH);
  ssAllHigh();
  byte ver = rfidDev[index].PCD_ReadRegister(MFRC522::VersionReg);
  if (ver == 0x00 || ver == 0xFF) {
    rfidDev[index].PCD_Init(SS_PINS[index], RST_PINS[index]);
    pinMode(RST_PINS[index], OUTPUT);
    digitalWrite(RST_PINS[index], HIGH);
    ssAllHigh();
    ver = rfidDev[index].PCD_ReadRegister(MFRC522::VersionReg);
  }
  return ver;
}

bool chipAnswers(byte ver) {
  return ver != 0x00 && ver != 0xFF;
}

// PCD_Init이 쓰는 설정 레지스터. 카드 폴링은 이 값을 바꾸지 않으므로
// 달라졌다면 칩이 전압 강하 등으로 리셋된 것이다.
const MFRC522::PCD_Register RFID_SIG_REGS[] = {
  MFRC522::ModeReg, MFRC522::TxControlReg, MFRC522::TxASKReg, MFRC522::TModeReg,
  MFRC522::TPrescalerReg, MFRC522::TReloadRegH, MFRC522::TReloadRegL
};
const uint8_t RFID_SIG_N = sizeof(RFID_SIG_REGS) / sizeof(RFID_SIG_REGS[0]);
const unsigned long RFID_CHECK_MS = 1000;  // 리더마다 점검 간격
const unsigned long RFID_RETRY_MS = 5000;  // 칩이 응답하지 않을 때 다시 초기화하는 간격

struct ReaderHealth {
  byte sig[RFID_SIG_N];
  bool chipOk = false;
  bool sigCheck = true;            // 안테나는 켜져 있는데 값만 계속 바뀌는 칩이면 끈다
  uint8_t oddResets = 0;
  unsigned long oddWindowAt = 0;
  unsigned long checkedAt = 0;
};
ReaderHealth readerHealth[2];

enum ReaderCheck : uint8_t { READER_OK, READER_GONE, READER_RESET, READER_ODD };

void readSignature(uint8_t index, byte* out) {
  ssAllHigh();
  for (uint8_t k = 0; k < RFID_SIG_N; k++) out[k] = rfidDev[index].PCD_ReadRegister(RFID_SIG_REGS[k]);
}

void rememberReader(uint8_t index, byte ver) {
  ReaderHealth& h = readerHealth[index];
  h.chipOk = chipAnswers(ver);
  readSignature(index, h.sig);
  h.checkedAt = millis();
}

uint8_t inspectReader(uint8_t index) {
  ssAllHigh();
  MFRC522& reader = rfidDev[index];
  if (!chipAnswers(reader.PCD_ReadRegister(MFRC522::VersionReg))) return READER_GONE;
  if ((reader.PCD_ReadRegister(MFRC522::TxControlReg) & 0x03) != 0x03) return READER_RESET;  // 안테나 꺼짐
  const ReaderHealth& h = readerHealth[index];
  if (!h.sigCheck) return READER_OK;
  byte now[RFID_SIG_N];
  readSignature(index, now);
  return memcmp(now, h.sig, RFID_SIG_N) == 0 ? READER_OK : READER_ODD;
}

void printReaderTag(uint8_t index) {
  Serial.print("[RFID] RFID"); Serial.print(index + 1);
}

void printRfidStatus(uint8_t index) {
  ssAllHigh();
  byte ver = rfidDev[index].PCD_ReadRegister(MFRC522::VersionReg);
  if (!chipAnswers(ver)) ver = rfidDev[index].PCD_ReadRegister(MFRC522::VersionReg);
  printReaderTag(index);
  Serial.print(" ver=0x");
  Serial.print(ver, HEX);
  if (chipAnswers(ver)) Serial.println(" 연결됨");
  else Serial.println(" — 칩 응답 없음 (3.3V/SCK/MOSI/MISO/SS/RST)");
}

/**
 * 응답이 없을 때만 칩을 다시 초기화한다.
 * 안테나 비트나 설정값이 한 번 어긋났다고 리셋하면(RST 펄스) 그 리더는 카드를 못 읽는다.
 * RFID1에서 그 로그가 매초 반복되면 이쪽이다.
 */
void checkReader(uint8_t index) {
  ReaderHealth& h = readerHealth[index];
  h.checkedAt = millis();
  ssAllHigh();
  MFRC522& reader = rfidDev[index];
  byte ver = reader.PCD_ReadRegister(MFRC522::VersionReg);
  if (!chipAnswers(ver)) ver = reader.PCD_ReadRegister(MFRC522::VersionReg);
  if (!chipAnswers(ver)) {
    if (h.chipOk) {
      printReaderTag(index);
      Serial.println(" 응답 없음 → 다시 초기화");
    }
    ver = initReader(index, false);
    printRfidStatus(index);
    rememberReader(index, ver);
    return;
  }
  // 안테나가 꺼진 것은 고장이 아니다. 두 리더를 동시에 켜면 전파가 겹쳐 1번만 카드를 못 읽는다.
  // 버전(0xB2)은 안테나 없이 읽히므로, 연결됨이어도 카드는 안 읽힐 수 있다.
  if (!h.sigCheck) return;
  byte now[RFID_SIG_N];
  readSignature(index, now);
  if (memcmp(now, h.sig, RFID_SIG_N) == 0) return;
  readSignature(index, now);
  if (memcmp(now, h.sig, RFID_SIG_N) == 0) return;
  memcpy(h.sig, now, RFID_SIG_N);
  if (h.oddResets < 255) h.oddResets++;
  if (h.oddResets > 3) h.sigCheck = false;
}

/** 문이 움직인 뒤: 응답하던 리더만 점검한다. 없는 칩 재시도는 주기 점검에 맡긴다. */
void checkReadersAfterMove() {
  for (uint8_t i = 0; i < 2; i++) {
    if (readerHealth[i].chipOk) checkReader(i);
  }
}

/** 루프에서 리더를 하나씩 점검한다. 정상이면 레지스터 몇 개만 읽는다. */
void serviceReaders() {
  for (uint8_t i = 0; i < 2; i++) {
    const ReaderHealth& h = readerHealth[i];
    const unsigned long every = h.chipOk ? RFID_CHECK_MS : RFID_RETRY_MS;
    if (millis() - h.checkedAt >= every) { checkReader(i); return; }
  }
}

void initAllReaders() {
  ssAllHigh();
  resetHold(0);
  resetHold(1);
  SPI.begin();
  ssAllHigh();
  // 1번을 초기화하는 동안 2번은 리셋. 2번을 초기화할 때는 1번 SS만 HIGH — 리셋하면 1번 설정이 사라진다.
  const byte ver0 = initReader(0, true);
  const byte ver1 = initReader(1, false);
  ssAllHigh();
  pinMode(RST_PINS[0], OUTPUT);
  pinMode(RST_PINS[1], OUTPUT);
  digitalWrite(RST_PINS[0], HIGH);
  digitalWrite(RST_PINS[1], HIGH);
  rememberReader(0, ver0);
  rememberReader(1, ver1);
  rfidDev[0].PCD_SetAntennaGain(MFRC522::RxGain_max);
  rfidDev[1].PCD_SetAntennaGain(MFRC522::RxGain_max);
  rfidDev[0].PCD_AntennaOn();
  rfidDev[1].PCD_AntennaOn();
  printRfidStatus(0);
  printRfidStatus(1);
  readerHealth[1].checkedAt = millis() - RFID_CHECK_MS / 2;  // 두 리더 점검 시점을 엇갈린다
}

String uidToString(const MFRC522::Uid& uid) {
  String s;
  for (byte i = 0; i < uid.size; i++) {
    if (uid.uidByte[i] < 0x10) s += "0";
    s += String(uid.uidByte[i], HEX);
    if (i + 1 < uid.size) s += ":";
  }
  s.toUpperCase();
  return s;
}

// Arduino Servo.write(0..180) 과 같은 펄스. 닫힌 문만 주기적으로 다시 보낸다.
const int SERVO_MIN_US = 544;
const int SERVO_MAX_US = 2400;
unsigned long lastHoldFrameMs = 0;

int angleToUs(int angle) {
  if (angle < 0) angle = 0;
  if (angle > 180) angle = 180;
  return SERVO_MIN_US + (long)(SERVO_MAX_US - SERVO_MIN_US) * angle / 180;
}

int closedAngle(uint8_t index) {
  return index == 1 ? DOOR_CLOSED_DEG_2 : DOOR_CLOSED_DEG;
}

unsigned long slotSweepMs(uint8_t index) {
  int travel = closedAngle(index) - DOOR_OPEN_DEG;
  if (travel < 0) travel = -travel;
  return (unsigned long)(travel / DOOR_STEP_DEG) * DOOR_STEP_MS;
}

/**
 * 닫힌 문 유지 펄스. 11월 26일까지는 인터럽트를 끄지 않았고 두 리더가 카드를 읽었다.
 * 12월 3일에 펄스 동안 인터럽트를 끄면서(약 2ms) 1번부터 카드가 빠지기 시작했다.
 * 문은 20ms마다 같은 각도를 받고, 그 사이 150µs는 전류가 겹치지 않게 비운다.
 */
void pulseServo(uint8_t index) {
  if (!ENABLE_SERVO) return;
  const int us = angleToUs(slots[index].angle);
  digitalWrite(SERVO_PINS[index], HIGH);
  delayMicroseconds(us);
  digitalWrite(SERVO_PINS[index], LOW);
  delayMicroseconds(150);
}

/** 닫힌 슬롯만 유지 펄스. 카드 SPI 도중에는 호출하지 않는다. */
void serviceClosedServos() {
  if (!ENABLE_SERVO) return;
  if (millis() - lastHoldFrameMs < 20) return;
  bool pulsed = false;
  for (uint8_t i = 0; i < 2; i++) {
    if (slots[i].angle != closedAngle(i)) continue;
    pulseServo(i);
    pulsed = true;
  }
  if (pulsed) lastHoldFrameMs = millis();
}

void waitBusyUs(unsigned long us) {
  const unsigned long start = micros();
  while ((unsigned long)(micros() - start) < us) { }
}

// 0 자동, 1 열림(빨강), 2 닫힘(빨강 깜빡). 공통 애노드라 켤 때 LOW.
uint8_t ledForce = 0;
uint8_t ledDrawn = 0xFF;
unsigned long theftLedUntil = 0;
const unsigned long THEFT_LED_MS = 20000UL;
const unsigned long THEFT_GONE_MS = 4000UL;
String storedUid[2];
bool theftArmed[2] = { false, false };
bool theftHold[2] = { false, false };
unsigned long theftGoneSince[2] = { 0, 0 };

void startTheftLed() {
  theftLedUntil = millis() + THEFT_LED_MS;
}

void showLed() {
  if (rgbBootActive) return;
  if ((long)(theftLedUntil - millis()) > 0) {
    const bool on = ((millis() / 80) % 2) == 0;
    const uint8_t next = on ? 1 : 0;
    if (next == ledDrawn) return;
    ledDrawn = next;
    rgbPins();
    digitalWrite(RGB_R, on ? LOW : HIGH);
    digitalWrite(RGB_G, HIGH);
    digitalWrite(RGB_B, HIGH);
    return;
  }
  uint8_t mode = ledForce;
  if (!mode) {
    bool ready = false;
    for (uint8_t i = 0; i < 2; i++) {
      if (umbrellaHere(slots[i])) ready = true;
    }
    mode = ready ? 3 : 0;
  }
  const bool blinkOn = ((millis() / 180) % 2) == 0;
  const bool red = mode == 1 || (mode == 2 && blinkOn);
  const bool green = mode == 3;
  const uint8_t next = (red ? 1 : 0) | (green ? 2 : 0);
  if (next == ledDrawn) return;
  ledDrawn = next;
  rgbPins();
  digitalWrite(RGB_R, red ? LOW : HIGH);
  digitalWrite(RGB_G, green ? LOW : HIGH);
  digitalWrite(RGB_B, HIGH);
}

bool armStartPost = false;
Slot* armStartSlot = nullptr;
const char* armStartAction = "";

void postServoStartAsync(Slot& s, const char* action);
void finishDetachedHttp();

void armMotorStart(Slot& s, const char* action) {
  armStartSlot = &s;
  armStartAction = action;
  armStartPost = true;
}

void flushMotorStart() {
  if (!armStartPost || !armStartSlot || !armStartAction) return;
  armStartPost = false;
  postServoStartAsync(*armStartSlot, armStartAction);
}

/** 프레임마다 1도씩 움직인다. 첫 펄스부터 마지막 프레임까지 걸린 시간(ms)을 돌려준다. */
unsigned long moveDoor(Slot& s, int target) {
  if (s.angle == target) {
    flushMotorStart();
    return 0;
  }
  Serial.print("[SERVO] slot "); Serial.print(s.id);
  Serial.print(" "); Serial.print(s.angle); Serial.print(" -> "); Serial.println(target);
  if (!ENABLE_SERVO) { s.angle = target; return 0; }
  const int dir = target > s.angle ? 1 : -1;
  bool armed = false;
  const unsigned long sweepStart = millis();
  while (s.angle != target) {
    int next = s.angle + dir;
    if ((dir > 0 && next > target) || (dir < 0 && next < target)) next = target;
    s.angle = next;
    const unsigned long frameStart = micros();
    pulseServo(s.id - 1);
    const uint8_t other = s.id == 1 ? 1 : 0;
    if (slots[other].angle == closedAngle(other)) pulseServo(other);
    lastHoldFrameMs = millis();
    if (!armed) {
      armed = true;
      flushMotorStart();
    }
    showLed();
    const unsigned long frameUs = (unsigned long)DOOR_STEP_MS * 1000UL;
    const unsigned long used = micros() - frameStart;
    if (used < frameUs) waitBusyUs(frameUs - used);
  }
  return millis() - sweepStart;
}

unsigned long openDoor(Slot& s) {
  ledForce = 1;
  showLed();
  const unsigned long sweepMs = moveDoor(s, DOOR_OPEN_DEG);
  ledForce = 0;
  checkReadersAfterMove();
  return sweepMs;
}

unsigned long closeDoor(Slot& s) {
  ledForce = 2;
  showLed();
  const unsigned long sweepMs = moveDoor(s, closedAngle(s.id - 1));
  ledForce = 0;
  checkReadersAfterMove();
  return sweepMs;
}

// ---------- 링크 ----------
bool isWired() {
  return wiredMode && (millis() - lastPingMs < WIRED_TIMEOUT_MS);
}

void updateLinkMode() {
  static bool prev = false;
  bool now = isWired();
  if (now == prev) return;
  prev = now;
  Serial.println(now ? "[LINK] WIRED (USB bridge)" : "[LINK] WIFI (Firestore)");
}

// ---------- 이벤트 ----------
void reportEventFirebase(uint8_t slotNo, const char* cmd, const char* kind, const String& extra,
                         const char* phase, unsigned long moveMs, unsigned long sinceStart);
void enqueueEvent(const Slot& s, const char* kind, const String& extra);
bool enqueueDone(const String& id);
void reportSenseIr(Slot& s);
void startSenseRfid(Slot& s);

void printCmdToken(const Slot& s) {
  if (!s.cmd.length()) return;
  Serial.print(' ');
  Serial.print(s.cmd);
}

void reportEvent(const Slot& s, const char* kind, const String& extra) {
  if (!isWired()) { enqueueEvent(s, kind, extra); return; }
  if (strcmp(kind, "rfid") == 0) {
    Serial.print("EVENT RFID "); Serial.print(s.id); Serial.print(' '); Serial.print(extra);
    printCmdToken(s); Serial.println();
  } else if (strcmp(kind, "return_ok") == 0) {
    Serial.print("EVENT RETURN_OK "); Serial.print(s.id);
    printCmdToken(s); Serial.println();
  } else if (strcmp(kind, "theft") == 0) {
    Serial.print("EVENT THEFT "); Serial.print(s.id); Serial.print(' ');
    Serial.println(extra.length() ? extra : "-");
  } else {
    Serial.print("EVENT SERVO "); Serial.print(s.id); Serial.print(' '); Serial.print(extra);
    printCmdToken(s); Serial.println();
  }
}

void reportServo(const Slot& s, const char* action, const char* phase, unsigned long moveMs, unsigned long startMs);
void announceServoStart(Slot& s, const char* action);

// ---------- 문 감시 (자동 닫힘) ----------
void startWatch(Slot& s, bool isReturn) {
  s.door = isReturn ? RET_WAIT_DETECT : RENT_WAIT_PRESENT;
  s.stateAt = s.openedAt = millis();
  s.irSince = 0;
  s.rfidOk = false;
  Serial.print(isReturn ? "[DOOR] return-watch slot " : "[DOOR] rent-watch slot ");
  Serial.println(s.id);
}

void pardonTheft(uint8_t idx) {
  theftHold[idx] = true;
  theftArmed[idx] = false;
  theftGoneSince[idx] = 0;
  storedUid[idx] = "";
}

void serviceTheft() {
  const unsigned long now = millis();
  for (uint8_t i = 0; i < 2; i++) {
    if (theftHold[i] || slots[i].door != DOOR_IDLE) {
      theftGoneSince[i] = 0;
      continue;
    }
    if (umbrellaHere(slots[i])) {
      storedUid[i] = rfidSeen[i];
      storedUid[i].replace(":", "");
      theftArmed[i] = true;
      theftGoneSince[i] = 0;
      continue;
    }
    if (!theftArmed[i] || irPresent(slots[i])) {
      theftGoneSince[i] = 0;
      continue;
    }
    if (!theftGoneSince[i]) theftGoneSince[i] = now;
    if (now - theftGoneSince[i] < THEFT_GONE_MS) continue;
    String uid = storedUid[i];
    theftArmed[i] = false;
    theftGoneSince[i] = 0;
    storedUid[i] = "";
    Serial.print("[THEFT] slot "); Serial.print(i + 1);
    Serial.print(" uid="); Serial.println(uid.length() ? uid : "-");
    reportEvent(slots[i], "theft", uid);
    startTheftLed();
  }
}

void finishWatch(Slot& s, const char* action) {
  s.door = DOOR_IDLE;
  announceServoStart(s, action);
  const unsigned long t0 = millis();
  const unsigned long sweep = closeDoor(s);
  Serial.print("[DOOR] "); Serial.print(action); Serial.print(" slot "); Serial.println(s.id);
  reportServo(s, action, "done", sweep, t0);
  s.cmd = "";
  theftHold[s.id - 1] = false;
}

/**
 * canMove=false: HTTPS를 기다리는 중(pauseNet)이다. 상태만 넘기고 닫기는 루프에서 한다.
 * 닫기는 1.4초 동안 모터를 돌린다. 요청 도중에 하면 그 요청 시간이 지나 버리고,
 * 다른 문이 막 움직이기 시작한 순간(시작 알림 전송 중)이면 모터가 겹친다.
 */
void updateWatch(Slot& s, bool canMove) {
  if (s.door == DOOR_IDLE) return;
  const unsigned long now = millis();
  const bool isReturn = s.door >= RET_WAIT_DETECT;

  if (now - s.openedAt >= OPEN_MAX_MS) {
    if (canMove) finishWatch(s, isReturn ? "auto_close_return_timeout" : "auto_close_timeout");
    return;
  }

  switch (s.door) {
    case RET_WAIT_DETECT: {
      if (!umbrellaHere(s)) { s.irSince = 0; return; }
      if (!s.irSince) s.irSince = now;
      if (now - s.irSince < IR_HOLD_MS) return;
      Serial.print("[DOOR] return detected slot "); Serial.println(s.id);
      reportEvent(s, "return_ok", "rfid_ir");
      s.door = RET_WAIT_DELAY;
      s.stateAt = now;
      return;
    }
    case RET_WAIT_DELAY:
      if (canMove && now - s.stateAt >= RETURN_CLOSE_DELAY_MS) finishWatch(s, "auto_close_return");
      return;

    case RENT_WAIT_PRESENT:
      if (umbrellaHere(s)) {
        Serial.print("[DOOR] umbrella present slot "); Serial.println(s.id);
        s.door = RENT_WAIT_GONE;
        s.irSince = 0;
      } else if (now - s.stateAt >= OPEN_PRESENT_WAIT_MS) {
        Serial.print("[DOOR] already empty slot "); Serial.println(s.id);
        s.door = RENT_WAIT_GONE;
        s.irSince = now;
      }
      return;
    case RENT_WAIT_GONE:
      if (umbrellaHere(s)) { s.irSince = 0; return; }
      if (!s.irSince) s.irSince = now;
      if (now - s.irSince >= IR_GONE_STABLE_MS) {
        Serial.print("[DOOR] umbrella gone slot "); Serial.println(s.id);
        s.door = RENT_WAIT_DELAY;
        s.stateAt = now;
      }
      return;
    case RENT_WAIT_DELAY:
      if (umbrellaHere(s)) {       // 다시 넣음 → 꺼냄 대기로 복귀
        s.door = RENT_WAIT_GONE;
        s.irSince = 0;
        return;
      }
      if (canMove && now - s.stateAt >= AUTO_CLOSE_DELAY_MS) finishWatch(s, "auto_close");
      return;
    default:
      return;
  }
}

void serviceDoors() {
  for (Slot& s : slots) updateWatch(s, true);
}

/**
 * 새 카드만 한 번 읽는다. 읽은 뒤 슬립이면 우산이 IR에서 빠질 때까지 다시 깨우지 않는다.
 */
bool readPresentCard(MFRC522& reader) {
  ssAllHigh();
  return reader.PICC_IsNewCardPresent() && reader.PICC_ReadCardSerial();
}

void publishRfid(Slot& s, const String& uid) {
  const uint8_t idx = s.id - 1;
  const bool changed = rfidSeen[idx] != uid;
  rfidSeen[idx] = uid;
  rfidMisses[idx] = 0;
  if (changed) {
    presenceDirty = true;
    Serial.print("[RFID] slot "); Serial.print(s.id);
    if (uid.length()) { Serial.print(" UID="); Serial.println(uid); }
    else Serial.println(" clear");
    Serial.print("EVENT RFID "); Serial.print(s.id); Serial.print(' ');
    Serial.println(uid.length() ? uid : "-");
  }
  if (!uid.length()) return;
  if (!tagRegistered(uid)) {
    Serial.print("[RFID] 미등록 "); Serial.println(uid);
  }
  if (s.door == RET_WAIT_DETECT && !s.rfidOk && tagRegistered(uid)) {
    s.rfidOk = true;
    reportEvent(s, "rfid", uid);
    return;
  }
  if (s.senseRfid && millis() - s.senseRfidAt <= SENSE_RFID_MS) {
    s.senseRfid = false;
    reportEvent(s, "rfid", uid);
  }
}

/** 두 리더를 같이 읽는다. 1번을 건너뛰면 2번 카드 읽기도 멈춘다. */
void handleReader(Slot& s) {
  if (s.senseRfid && millis() - s.senseRfidAt > SENSE_RFID_MS) {
    Serial.print("[RFID] sense timeout slot "); Serial.println(s.id);
    s.senseRfid = false;
  }
  const uint8_t idx = s.id - 1;
  if (rfidLatched[idx]) return;
  MFRC522& reader = rfidDev[idx];
  bool ok = readPresentCard(reader);
  // 안테나가 꺼져 있으면 리셋하지 않고 켠 뒤 한 번만 더 읽는다.
  if (!ok) {
    ssAllHigh();
    byte tx = reader.PCD_ReadRegister(MFRC522::TxControlReg);
    if ((tx & 0x03) != 0x03) {
      reader.PCD_AntennaOn();
      reader.PCD_SetAntennaGain(MFRC522::RxGain_max);
      ok = readPresentCard(reader);
    } else if (rfidSeen[idx].length()) {
      checkReader(idx);
      ok = readPresentCard(reader);
    }
  }
  if (!ok) {
    if (rfidSeen[idx].length()) {
      if (!rfidMisses[idx]) rfidMissSince[idx] = millis();
      if (rfidMisses[idx] < 255) rfidMisses[idx]++;
      if (rfidMisses[idx] >= RFID_MISS_COUNT && millis() - rfidMissSince[idx] > RFID_MISS_MS) publishRfid(s, "");
    }
    return;
  }
  const String uid = uidToString(reader.uid);
  reader.PICC_HaltA();
  reader.PCD_StopCrypto1();
  rfidLatched[idx] = true;
  publishRfid(s, uid);
}

/** IR에서 우산이 빠진 뒤 RFID_LEAVE_MS가 지나야 그 칸을 다시 읽는다. */
void releaseRfidLatch(uint8_t idx) {
  rfidLatched[idx] = false;
  rfidLeaveSince[idx] = 0;
  if (rfidSeen[idx].length()) publishRfid(slots[idx], "");
}

/** 한 샘플의 IR 꺼짐은 무시한다. 카드는 이미 재운 상태라 바로 지우면 다시 못 잡는다. */
void serviceRfidLatch() {
  const unsigned long now = millis();
  for (uint8_t i = 0; i < 2; i++) {
    const bool holding = rfidLatched[i] || rfidSeen[i].length();
    if (!holding || irPresent(slots[i])) {
      rfidLeaveSince[i] = 0;
      continue;
    }
    if (!rfidLeaveSince[i]) rfidLeaveSince[i] = now;
    if (now - rfidLeaveSince[i] < RFID_LEAVE_MS) continue;
    releaseRfidLatch(i);
  }
}

/** 시리얼로만 알린다. 모터 앞에서 HTTPS를 열지 않는다. */
void announceServoStart(Slot& s, const char* action) {
  Serial.print("EVENT SERVO ");
  Serial.print(s.id);
  Serial.print(' ');
  Serial.print(action);
  Serial.print(" start ");
  Serial.print(slotSweepMs(s.id - 1));
  Serial.print(" 0");
  printCmdToken(s);
  Serial.println();
}

/** 장치 테스트 전용. 대여/반납 감시는 시작하지 않는다. */
void testServo(Slot& s, bool opening, const String& cmdId) {
  pardonTheft(s.id - 1);
  s.door = DOOR_IDLE;
  s.cmd = cmdId;
  s.irSince = 0;
  s.rfidOk = false;
  if (opening) armMotorStart(s, "test_open");
  else announceServoStart(s, "test_close");
  const unsigned long t0 = millis();
  const unsigned long sweep = opening ? openDoor(s) : closeDoor(s);
  finishDetachedHttp();
  presenceDirty = true;
  reportServo(s, opening ? "test_open" : "test_close", "done", sweep, t0);
  theftHold[s.id - 1] = false;
}

void executeCommand(Slot& s, bool isReturn, const String& cmdId) {
  pardonTheft(s.id - 1);
  s.cmd = cmdId;
  const char* action = isReturn ? "open_return" : "open";
  armMotorStart(s, action);
  const unsigned long t0 = millis();
  const unsigned long sweep = openDoor(s);
  startWatch(s, isReturn);
  finishDetachedHttp();  // 응답을 기다리는 동안에도 감시가 돌도록 감시를 먼저 시작한다
  presenceDirty = true;
  reportServo(s, action, "done", sweep, t0);
}

void splitSlotCmd(const String& line, int prefix, int& slotNo, String& cmdId) {
  String rest = line.substring(prefix);
  rest.trim();
  const int sp = rest.indexOf(' ');
  if (sp < 0) { slotNo = rest.toInt(); cmdId = ""; return; }
  slotNo = rest.substring(0, sp).toInt();
  cmdId = rest.substring(sp + 1);
  cmdId.trim();
}

// ---------- 시리얼 (USB 브리지) ----------
void handleSerialLine(String line) {
  line.trim();
  if (!line.length()) return;
  if (line == "PING") {
    lastPingMs = millis();
    wiredMode = true;
    Serial.println("PONG");
    return;
  }
  if (line.startsWith("SENSE_IR ")) {
    const int slotNo = line.substring(9).toInt();
    Slot* s = slotByNo(slotNo);
    if (!s) { Serial.println("ERR SENSE_IR bad slot"); return; }
    lastPingMs = millis();
    wiredMode = true;
    reportSenseIr(*s);
    return;
  }
  if (line.startsWith("SENSE_RFID ")) {
    const int slotNo = line.substring(11).toInt();
    Slot* s = slotByNo(slotNo);
    if (!s) { Serial.println("ERR SENSE_RFID bad slot"); return; }
    lastPingMs = millis();
    wiredMode = true;
    startSenseRfid(*s);
    Serial.print("ACK SENSE_RFID "); Serial.println(slotNo);
    return;
  }
  if (line.startsWith("TEST_OPEN ") || line.startsWith("TEST_CLOSE ")) {
    const bool opening = line.startsWith("TEST_OPEN ");
    int slotNo = 0;
    String cmdId;
    splitSlotCmd(line, opening ? 10 : 11, slotNo, cmdId);
    Slot* s = slotByNo(slotNo);
    if (!s) { Serial.println(opening ? "ERR TEST_OPEN bad slot" : "ERR TEST_CLOSE bad slot"); return; }
    lastPingMs = millis();
    wiredMode = true;
    Serial.print("ACK "); Serial.println(opening ? "TEST_OPEN" : "TEST_CLOSE");
    testServo(*s, opening, cmdId);
    Serial.print("DONE "); Serial.print(opening ? "TEST_OPEN " : "TEST_CLOSE ");
    Serial.println(slotNo);
    return;
  }
  const bool isReturn = line.startsWith("OPEN_RETURN ");
  if (!isReturn && !line.startsWith("OPEN ")) return;
  const char* verb = isReturn ? "OPEN_RETURN" : "OPEN";
  int slotNo = 0;
  String cmdId;
  splitSlotCmd(line, isReturn ? 12 : 5, slotNo, cmdId);
  Slot* s = slotByNo(slotNo);
  if (!s) { Serial.print("ERR "); Serial.print(verb); Serial.println(" bad slot"); return; }
  lastPingMs = millis();
  wiredMode = true;
  Serial.print("ACK "); Serial.print(verb); Serial.print(' '); Serial.println(slotNo);
  executeCommand(*s, isReturn, cmdId);
  Serial.print("DONE "); Serial.print(verb); Serial.print(' '); Serial.println(slotNo);
}

void pollSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (serialBuf.length()) { handleSerialLine(serialBuf); serialBuf = ""; }
    } else {
      serialBuf += c;
      if (serialBuf.length() > 120) serialBuf = "";
    }
  }
}

// ---------- JSON 헬퍼 (Firestore REST) ----------
/** "key": "value" (탑레벨 문자열) */
String jsonString(const String& json, const char* key, int from = 0) {
  String k = String("\"") + key + "\"";
  int i = json.indexOf(k, from);
  if (i < 0) return "";
  i = json.indexOf(':', i + k.length());
  if (i < 0) return "";
  i = json.indexOf('"', i);
  if (i < 0) return "";
  int j = ++i;
  while (j < (int)json.length() && !(json[j] == '"' && json[j - 1] != '\\')) j++;
  if (j >= (int)json.length()) return "";   // 잘린 응답
  return json.substring(i, j);
}

/** "field": { "typeKey": "value" } — from~to 범위 안에서만 */
String fieldValue(const String& json, const char* field, const char* typeKey, int from, int to) {
  String needle = String("\"") + field + "\"";
  int i = json.indexOf(needle, from);
  if (i < 0 || (to > 0 && i > to)) return "";
  String tk = String("\"") + typeKey + "\":";
  int v = json.indexOf(tk, i);
  if (v < 0 || v - i > 80 || (to > 0 && v > to)) return "";
  v += tk.length();
  while (v < (int)json.length() && (json[v] == ' ' || json[v] == '"')) v++;
  int e = v;
  while (e < (int)json.length() && json[e] != '"' && json[e] != ',' && json[e] != '}' && json[e] != '\n') e++;
  String out = json.substring(v, e);
  out.trim();
  return out;
}

/** ms 문자열("1762225965123") → 초 */
unsigned long msStringToSec(const String& ms) {
  if (ms.length() <= 3) return 0;
  return (unsigned long)ms.substring(0, ms.length() - 3).toInt();
}

// ---------- 네트워크 ----------
bool wifiConfigured() {
  return strlen(WIFI_SSID) > 0 && strcmp(WIFI_SSID, "YOUR_SSID") != 0;
}

/** DNS/NTP 준비 — 시각이 1970이면 TLS 검증이 실패하는 펌웨어가 있어 한 번 대기 */
bool waitForNetworkReady() {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (WiFi.localIP() == IPAddress(0, 0, 0, 0)) {
    Serial.println("[NET] IP 0.0.0.0 — DHCP/2.4GHz 확인");
    return false;
  }
  if (netReadyOnce) return true;
  // DNS가 안 되면 요청마다 20초씩 기다리게 된다. 실패 뒤에는 잠시 바로 false를 돌려준다.
  if (dnsFailAt && millis() - dnsFailAt < WIFI_RETRY_MS) return false;

  IPAddress dnsIp;
  unsigned long start = millis();
  while (WiFi.hostByName("identitytoolkit.googleapis.com", dnsIp) != 1) {
    if (millis() - start > 20000) {
      Serial.println("[NET] DNS fail — 인터넷/방화벽 확인");
      dnsFailAt = millis();
      return false;
    }
    waitServiced(500);
  }
  dnsFailAt = 0;
  Serial.print("[NET] DNS OK "); Serial.println(dnsIp);

  start = millis();
  while (millis() - start < 8000) {
    if (nowEpochSec()) { Serial.println("[NET] NTP OK"); break; }
    waitServiced(500);
  }
  if (!clockSet) Serial.println("[NET] NTP 미동기(경고) — HTTP Date 로 시계 보정");
  netReadyOnce = true;
  return true;
}

void rgbPins() {
  pinMode(RGB_R, OUTPUT);
  pinMode(RGB_G, OUTPUT);
  pinMode(RGB_B, OUTPUT);
}

// 공통 애노드: V=5V, 색 핀은 캐소드. LOW일 때 켜지고 HIGH일 때 꺼진다.
// A1~A3는 하드웨어 PWM이 없다. 한 주기를 1.6ms(약 600Hz)로 짧게 끊어 깜빡임이 보이지 않게 한다.
void rgbWrite(uint8_t r, uint8_t g, uint8_t b) {
  for (uint8_t i = 0; i < 20; i++) {
    const uint8_t mark = (uint8_t)(i * 12);
    digitalWrite(RGB_R, r > mark ? LOW : HIGH);
    digitalWrite(RGB_G, g > mark ? LOW : HIGH);
    digitalWrite(RGB_B, b > mark ? LOW : HIGH);
    delayMicroseconds(80);
  }
}

void rgbOff() {
  rgbPins();
  digitalWrite(RGB_R, HIGH);
  digitalWrite(RGB_G, HIGH);
  digitalWrite(RGB_B, HIGH);
}

void rgbBegin() {
  rgbPins();
  rgbBootActive = true;
  rgbBootStart = millis();
  rgbWrite(255, 0, 0);
  Serial.println("[RGB] common-anode boot");
}

void rgbEnd() {
  if (!rgbBootActive) return;
  rgbBootActive = false;
  rgbOff();
  Serial.println("[RGB] off");
}

void hueToRgb(uint8_t hue, uint8_t& r, uint8_t& g, uint8_t& b) {
  const uint8_t region = hue / 43;
  const uint8_t rem = (uint8_t)((hue - region * 43) * 6);
  const uint8_t q = (uint8_t)(255 - rem);
  switch (region) {
    case 0: r = 255; g = rem; b = 0; break;
    case 1: r = q;   g = 255; b = 0; break;
    case 2: r = 0;   g = 255; b = rem; break;
    case 3: r = 0;   g = q;   b = 255; break;
    case 4: r = rem; g = 0;   b = 255; break;
    default: r = 255; g = 0;  b = q; break;
  }
}

/** 약 12초에 빨강 → 보라 한 바퀴. 그 뒤에는 보라를 유지한다. */
uint8_t bootHue() {
  const unsigned long span = 12000;
  unsigned long elapsed = millis() - rgbBootStart;
  if (elapsed >= span) return 210;
  return (uint8_t)((elapsed * 210UL) / span);
}

/** 부팅 중이면 공통 애노드 무지개를 켜 둔 채 기다린다. */
void rgbService(unsigned long ms) {
  if (!rgbBootActive) { delay(ms); return; }
  const unsigned long start = millis();
  while ((unsigned long)(millis() - start) < ms) {
    uint8_t r, g, b;
    hueToRgb(bootHue(), r, g, b);
    rgbWrite(r, g, b);
  }
}

void printWifiOk() {
  Serial.print("[WIFI] OK "); Serial.print(WiFi.localIP());
  Serial.print(" fw="); Serial.println(WiFi.firmwareVersion());
}

/** 부팅 때만 무지개를 켜 둔 채 연결을 끝까지 기다린다. */
void connectWifiAtBoot() {
  if (WiFi.status() != WL_CONNECTED) {
    lastWifiTryMs = millis();
    Serial.print("[WIFI] connect "); Serial.println(WIFI_SSID);
    netReadyOnce = false;
    WiFi.disconnect();
    rgbService(100);
    rgbPins();
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    rgbPins();
    unsigned long start = millis();
    unsigned long lastDot = start;
    while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_JOIN_MS) {
      rgbService(40);
      if (millis() - lastDot >= 300) {
        lastDot = millis();
        Serial.print(".");
      }
    }
    Serial.println();
  } else {
    Serial.println("[WIFI] already connected — boot rainbow");
  }
  unsigned long elapsed = millis() - rgbBootStart;
  if (elapsed < 12000) rgbService(12000 - elapsed);
  rgbEnd();
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[WIFI] fail — 2.4GHz / SSID·비번 확인");
    return;
  }
  printWifiOk();
  waitForNetworkReady();
}

/**
 * 부팅 뒤 재연결은 시작만 하고 돌아간다. 결과는 다음 호출에서 본다.
 * 연결을 기다리며 막혀 있으면 그동안 문 감시, 닫힌 문 유지, IR, RFID가 모두 멈춘다.
 */
void ensureWifi() {
  if (!ENABLE_WIFI) return;
  if (!wifiConfigured()) {
    static bool warned = false;
    if (!warned) { warned = true; Serial.println("[WIFI] SSID 미설정 — 유선(bridge)만 사용 가능"); }
    return;
  }
  if (rgbBootActive) { connectWifiAtBoot(); return; }

  if (WiFi.status() == WL_CONNECTED) {
    if (wifiJoining || wifiLost) {  // 실패한 시도 뒤 모뎀이 스스로 붙은 경우도 알린다
      wifiJoining = false;
      wifiLost = false;
      printWifiOk();
    }
    return;
  }
  wifiLost = true;
  if (wifiJoining) {
    if (millis() - wifiJoinAt < WIFI_JOIN_MS) return;
    wifiJoining = false;
    lastWifiTryMs = millis();
    Serial.println("[WIFI] fail — 2.4GHz / SSID·비번 확인");
    return;
  }
  if (millis() - lastWifiTryMs < WIFI_RETRY_MS) return;

  lastWifiTryMs = millis();
  Serial.print("[WIFI] connect "); Serial.println(WIFI_SSID);
  netReadyOnce = false;
  WiFi.disconnect();
  WiFi.setTimeout(0);  // begin()이 접속 명령만 보내고 바로 돌아온다
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  wifiJoining = true;
  wifiJoinAt = millis();
}

char sslHost[40] = "";
bool sslAlive = false;

void sslDrop() {
  if (ssl.connected()) ssl.stop();
  sslAlive = false;
  sslHost[0] = 0;
}

/** 같은 호스트면 TLS 핸드셰이크를 다시 하지 않는다. 명령 지연의 대부분이 여기였다. */
bool sslEnsure(const char* host) {
  if (sslAlive && ssl.connected() && strcmp(sslHost, host) == 0) return true;
  sslDrop();
  for (int i = 0; i < 2; i++) {
    if (ssl.connect(host, 443)) {
      strncpy(sslHost, host, sizeof(sslHost) - 1);
      sslHost[sizeof(sslHost) - 1] = 0;
      sslAlive = true;
      return true;
    }
    delay(40);
  }
  Serial.print("[HTTPS] connect fail "); Serial.println(host);
  return false;
}

void pollSerial();
void pollIrEdges();
void handleReader(Slot& s);

static uint8_t httpsDepth = 0;
bool httpDetach = false;
const unsigned long DETACHED_READ_MS = 500;  // 응답은 보통 문이 움직이는 1.4초 안에 이미 와 있다

bool readHttpResponse(String& responseOut, unsigned long limitMs);

/**
 * 문 시작 알림의 응답을 마저 읽고 연결을 다음 요청에 그대로 쓴다.
 * 끊으면 다음 요청이 TLS를 다시 해야 하고, 그동안(약 1.2초) 모뎀에 막혀 닫힌 문 유지와 센서가 멈춘다.
 */
void finishDetachedHttp() {
  if (!httpDetach) return;
  httpDetach = false;
  httpsDepth++;
  String resp;
  readHttpResponse(resp, DETACHED_READ_MS);
  httpsDepth--;
}

/** HTTPS를 기다리는 빈 시간에 센서를 읽는다. 응답 바이트가 오면 바로 받는다. */
void serviceSensorsIfIdle() {
  pollIrEdges();
  if (ssl.available()) return;
  static unsigned long lastRfid = 0;
  if (millis() - lastRfid < 20) return;
  lastRfid = millis();
  static uint8_t which = 0;
  handleReader(slots[which]);
  which ^= 1;
}

void pauseNet() {
  serviceSensorsIfIdle();
  serviceClosedServos();
  for (Slot& s : slots) updateWatch(s, false);
  if (!ssl.available()) delay(1);
}

/** 네트워크를 기다리는 동안에도 닫힌 문 유지, IR/RFID, 문 감시 상태를 계속 돌린다. */
void waitServiced(unsigned long ms) {
  const unsigned long start = millis();
  while (millis() - start < ms) pauseNet();
}

/** millis()가 49.7일마다 0으로 돌아가도 맞도록 마감 시각 대신 경과 시간으로 잰다. */
bool timeLeft(unsigned long since, unsigned long ms) {
  return millis() - since < ms;
}

bool readBodyBytes(String& out, long remain, unsigned long since, unsigned long limitMs) {
  char tmp[161];
  while (remain > 0 && timeLeft(since, limitMs) && (int)out.length() < HTTP_BODY_MAX) {
    if (!ssl.available()) {
      if (!ssl.connected()) break;
      pauseNet();
      continue;
    }
    int want = 160;
    if ((long)want > remain) want = (int)remain;
    int room = HTTP_BODY_MAX - (int)out.length();
    if (want > room) want = room;
    if (want <= 0) break;
    int n = ssl.read((uint8_t*)tmp, (size_t)want);
    if (n <= 0) { delay(1); continue; }
    tmp[n] = 0;
    out += tmp;
    remain -= n;
  }
  return remain <= 0;
}

/** HTTPS 요청 (gzip 금지, Content-Length / chunked / close 지원). Date 헤더로 시계 보정. */
bool httpsRequestInner(const char* host, const char* method, const String& path,
                        const String& body, const String& bearer, String& responseOut,
                        int timeoutMs);

bool httpsRequest(const char* host, const char* method, const String& path,
                  const String& body, const String& bearer, String& responseOut,
                  int timeoutMs = 20000) {
  responseOut = "";
  if (httpsDepth) return false;
  finishDetachedHttp();
  httpsDepth++;
  const bool okReq = httpsRequestInner(host, method, path, body, bearer, responseOut, timeoutMs);
  httpsDepth--;
  return okReq;
}

bool httpsRequestInner(const char* host, const char* method, const String& path,
                               const String& body, const String& bearer, String& responseOut,
                               int timeoutMs) {
  lastHttpStatus = 0;  // 연결 전에 실패하면 이전 요청의 401이 남아 재로그인을 부르지 않게
  if (!waitForNetworkReady() || !sslEnsure(host)) return false;

  // print 한 번이 모뎀 AT 명령 하나(TLS 레코드 하나)다. 줄마다 보내지 않고 요청 전체를 한 번에 보낸다.
  String req;
  req.reserve(220 + path.length() + bearer.length() + body.length());
  req += method; req += ' '; req += path; req += " HTTP/1.1\r\n";
  req += "Host: "; req += host; req += "\r\n";
  req += "Connection: keep-alive\r\n";
  req += "Accept: application/json\r\n";
  req += "Accept-Encoding: identity\r\n";
  req += "User-Agent: UmbrellaLocker/2.0\r\n";
  if (bearer.length()) { req += "Authorization: Bearer "; req += bearer; req += "\r\n"; }
  if (body.length()) {
    req += "Content-Type: application/json\r\n";
    req += "Content-Length: "; req += String(body.length()); req += "\r\n\r\n";
    req += body;
  } else {
    req += "\r\n";
  }
  ssl.print(req);
  ssl.flush();
  return readHttpResponse(responseOut, (unsigned long)timeoutMs);
}

/** 응답 하나를 끝까지 읽는다. 끝까지 못 읽었거나 서버가 닫으면 연결을 버린다. */
bool readHttpResponse(String& responseOut, unsigned long limitMs) {
  const unsigned long since = millis();
  while (!ssl.available() && timeLeft(since, limitMs)) pauseNet();
  if (!ssl.available()) {
    Serial.println("[HTTPS] no response");
    sslDrop();
    return false;
  }

  // 앞 응답이 남긴 빈 줄이 있으면 건너뛴다. 빈 줄을 상태 줄로 읽으면 상태가 0이 된다.
  String statusLine;
  for (uint8_t i = 0; i < 3; i++) {
    statusLine = ssl.readStringUntil('\n');
    statusLine.trim();
    if (statusLine.length() || !timeLeft(since, limitMs)) break;
    while (!ssl.available() && timeLeft(since, limitMs)) pauseNet();
  }
  lastHttpStatus = 0;
  const int sp = statusLine.indexOf(' ');
  if (sp >= 0) lastHttpStatus = statusLine.substring(sp + 1).toInt();
  const bool ok = lastHttpStatus == 200 || lastHttpStatus == 201;

  bool chunked = false;
  bool respClose = false;
  long contentLength = -1;
  while (timeLeft(since, limitMs)) {
    if (!ssl.available()) {
      if (!ssl.connected()) break;
      pauseNet();
      continue;
    }
    String line = ssl.readStringUntil('\n');
    line.trim();
    if (!line.length()) break;
    String low = line;
    low.toLowerCase();
    if (low.startsWith("transfer-encoding:") && low.indexOf("chunked") >= 0) chunked = true;
    else if (low.startsWith("content-length:")) contentLength = low.substring(15).toInt();
    else if (low.startsWith("connection:") && low.indexOf("close") >= 0) respClose = true;
    else if (low.startsWith("date:")) noteClockSec(parseHttpDate(line.substring(5)));
  }

  bool drained = true;
  if (chunked) {
    while (timeLeft(since, limitMs) && (int)responseOut.length() < HTTP_BODY_MAX) {
      String sizeLine = ssl.readStringUntil('\n');
      sizeLine.trim();
      if (!sizeLine.length()) {
        if (!timeLeft(since, limitMs)) { drained = false; break; }
        pauseNet();
        continue;
      }
      long n = strtol(sizeLine.c_str(), nullptr, 16);
      if (n <= 0) {
        // 마지막 청크 "0" 뒤의 트레일러와 빈 줄까지 읽는다. 남기면 keep-alive 다음 응답이 밀린다.
        while (timeLeft(since, limitMs)) {
          String trailer = ssl.readStringUntil('\n');
          trailer.trim();
          if (!trailer.length()) break;
        }
        break;
      }
      if (!readBodyBytes(responseOut, n, since, limitMs)) { drained = false; break; }
      ssl.readStringUntil('\n');
    }
    if (!timeLeft(since, limitMs)) drained = false;
  } else if (contentLength > 0) {
    if (contentLength > HTTP_BODY_MAX || !readBodyBytes(responseOut, contentLength, since, limitMs)) drained = false;
  } else {
    while (timeLeft(since, limitMs)) {
      while (ssl.available()) {
        int b = ssl.read();
        if (b < 0) break;
        if ((int)responseOut.length() < HTTP_BODY_MAX) responseOut += (char)b;
      }
      if (!ssl.connected() && !ssl.available()) break;
      pauseNet();
    }
    drained = false; // 길이를 모르면 남은 바이트가 있을 수 있다
  }
  const bool looksError = responseOut.indexOf("\"error\"") >= 0;
  // 상태 줄을 놓쳐도 문서 JSON이면 성공이다. 하트비트 본문을 오류처럼 찍지 않는다.
  if (!ok && !looksError && responseOut.indexOf("\"name\"") >= 0) {
    lastHttpStatus = 200;
  }
  const bool success = lastHttpStatus == 200 || lastHttpStatus == 201;
  if (respClose || !success || !drained) sslDrop();

  if (!success && (lastHttpStatus >= 400 || looksError)) {
    Serial.print("[HTTPS] fail ");
    Serial.println(lastHttpStatus);
    const int n = responseOut.length() < 160 ? responseOut.length() : 160;
    if (n > 0) {
      Serial.print("[HTTPS] ");
      Serial.println(responseOut.substring(0, n));
    }
  }
  return success;
}

// ---------- Firebase ----------
String firestorePath(const String& tail) {
  return String("/v1/projects/") + FB_PROJECT + "/databases/(default)/documents" + tail;
}

bool firebaseLogin(bool force = false) {
  if (!force && idToken.length() && millis() - tokenAtMs < TOKEN_REFRESH_MS) return true;
  ensureWifi();
  if (WiFi.status() != WL_CONNECTED) return false;

  String body = String("{\"email\":\"") + DEVICE_EMAIL + "\",\"password\":\"" + DEVICE_PASS +
                "\",\"returnSecureToken\":true}";
  String resp;
  Serial.println("[AUTH] login…");
  if (!httpsRequest("identitytoolkit.googleapis.com", "POST",
                    String("/v1/accounts:signInWithPassword?key=") + FB_API_KEY, body, "", resp, 25000)) {
    Serial.println("[AUTH] fail");
    idToken = "";
    return false;
  }
  idToken = jsonString(resp, "idToken");
  if (!idToken.length()) {
    Serial.println("[AUTH] no idToken");
    if (resp.indexOf("EMAIL_NOT_FOUND") >= 0 || resp.indexOf("INVALID_PASSWORD") >= 0 ||
        resp.indexOf("INVALID_LOGIN_CREDENTIALS") >= 0) {
      Serial.println("[AUTH] device 이메일/비밀번호 확인 (firebase-config.js 와 동일해야 함)");
    }
    return false;
  }
  tokenAtMs = millis();
  Serial.println("[AUTH] OK");
  return true;
}

void parseTagList(const String& csv) {
  tagRegN = 0;
  int i = 0;
  while (i < (int)csv.length() && tagRegN < TAG_MAX) {
    int comma = csv.indexOf(',', i);
    if (comma < 0) comma = csv.length();
    String part = csv.substring(i, comma);
    part.trim();
    normalizeUid(part, tagReg[tagRegN], TAG_LEN);
    if (tagReg[tagRegN][0]) tagRegN++;
    i = comma + 1;
  }
  tagRegLoaded = true;
  tagRegAt = millis();
  Serial.print("[TAG] 등록 우산 "); Serial.println(tagRegN);
}

/** config/umbrella_tags 의 uids. 비어 있으면 등록된 우산이 없는 것이다. */
void refreshTags() {
  if (!ENABLE_WIFI || isWired()) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (tagRegLoaded && millis() - tagRegAt < 60000UL) return;
  static unsigned long failAt = 0;
  if (!tagRegLoaded && failAt && millis() - failAt < 15000UL) return;
  if (!firebaseLogin()) { failAt = millis(); return; }
  String resp;
  if (!httpsRequest("firestore.googleapis.com", "GET",
                    firestorePath("/config/umbrella_tags"), "", idToken, resp, 8000)) {
    failAt = millis();
    return;
  }
  parseTagList(fieldValue(resp, "uids", "stringValue", 0, (int)resp.length()));
}

bool firestoreWrite(const char* method, const String& path, const String& body) {
  if (!firebaseLogin()) return false;
  String resp;
  if (httpsRequest("firestore.googleapis.com", method, path, body, idToken, resp)) return true;
  // 400은 JSON 오류 — 재로그인해도 같은 본문이 또 거절되고 루프만 멈춘다
  if (lastHttpStatus != 401 && lastHttpStatus != 403) return false;
  if (!firebaseLogin(true)) return false;
  return httpsRequest("firestore.googleapis.com", method, path, body, idToken, resp);
}

/** 문 시작 알림만 보내고 응답은 기다리지 않는다. 응답은 문이 다 움직인 뒤 finishDetachedHttp가 읽는다. */
void postServoStartAsync(Slot& s, const char* action) {
  if (isWired() || !ENABLE_WIFI) {
    if (isWired()) announceServoStart(s, action);
    return;
  }
  finishDetachedHttp();
  // 문이 막 움직이기 시작한 순간이다. DNS/NTP를 처음부터 기다려야 하면(최대 28초) 알림을 건너뛴다.
  if (!netReadyOnce) return;
  if (!firebaseLogin() || !waitForNetworkReady() || !sslEnsure("firestore.googleapis.com")) return;
  const String created = epochMsString();
  String body = String("{\"fields\":{") +
                "\"station\":{\"stringValue\":\"" + STATION_CODE + "\"}," +
                "\"slot\":{\"integerValue\":\"" + String(s.id) + "\"}," +
                "\"kind\":{\"stringValue\":\"servo\"}," +
                "\"payload\":{\"mapValue\":{\"fields\":{" +
                "\"action\":{\"stringValue\":\"" + action + "\"}," +
                "\"phase\":{\"stringValue\":\"start\"}," +
                "\"move_ms\":{\"integerValue\":\"" + String(slotSweepMs(s.id - 1)) + "\"}," +
                "\"since_start_ms\":{\"integerValue\":\"0\"}," +
                "\"align\":{\"stringValue\":\"motor\"}," +
                "\"deg\":{\"integerValue\":\"" + String(closedAngle(s.id - 1)) + "\"}}}}," +
                (s.cmd.length() ? "\"cmd\":{\"stringValue\":\"" + s.cmd + "\"}," : String("")) +
                "\"created_at\":{\"integerValue\":\"" + created + "\"}}}";
  const String path = firestorePath("/device_events");
  String req;
  req.reserve(260 + path.length() + idToken.length() + body.length());
  req += "POST "; req += path; req += " HTTP/1.1\r\n";
  req += "Host: firestore.googleapis.com\r\n";
  req += "Connection: keep-alive\r\n";
  req += "Accept: application/json\r\n";
  req += "Accept-Encoding: identity\r\n";
  req += "Content-Type: application/json\r\n";
  req += "Authorization: Bearer "; req += idToken; req += "\r\n";
  req += "Content-Length: "; req += String(body.length()); req += "\r\n\r\n";
  req += body;
  httpsDepth++;
  ssl.print(req);
  ssl.flush();
  httpDetach = true;
  httpsDepth--;
}

bool markCommandDone(const String& docId) {
  String body = String("{\"fields\":{\"done\":{\"integerValue\":\"1\"},") +
                "\"done_at\":{\"integerValue\":\"" + epochMsString() + "\"}}}";
  bool ok = firestoreWrite("PATCH",
      firestorePath("/commands/" + docId + "?updateMask.fieldPaths=done&updateMask.fieldPaths=done_at"), body);
  Serial.println(ok ? "[CMD] done" : "[CMD] done 실패 — 다음 폴링에서 재시도");
  return ok;
}

void reportEventFirebase(uint8_t slotNo, const char* cmd, const char* kind, const String& extra,
                         const char* phase, unsigned long moveMs, unsigned long sinceStart) {
  // 각 값은 반드시 닫는다. "present":{"booleanValue":true,"source":{...}} 처럼
  // 다음 키를 값 안에 넣으면 Firestore 400 (Unknown name "source") 이 난다.
  String payload;
  if (strcmp(kind, "rfid") == 0) {
    payload = String("\"uid\":{\"stringValue\":\"") + extra + "\"}";
  } else if (strcmp(kind, "return_ok") == 0) {
    payload = String("\"via\":{\"stringValue\":\"") + extra + "\"}";
  } else if (strcmp(kind, "theft") == 0) {
    payload = String("\"uid\":{\"stringValue\":\"") + extra + "\"}";
  } else {
    payload = String("\"action\":{\"stringValue\":\"") + extra + "\"},\"deg\":{\"integerValue\":\"" + String(DOOR_OPEN_DEG) + "\"}";
    if (phase && phase[0]) {
      payload += ",\"phase\":{\"stringValue\":\"" + String(phase) + "\"}";
      payload += ",\"move_ms\":{\"integerValue\":\"" + String(moveMs) + "\"}";
      payload += ",\"since_start_ms\":{\"integerValue\":\"" + String(sinceStart) + "\"}";
    }
  }

  const String created = epochMsString();
  String body = String("{\"fields\":{") +
                "\"station\":{\"stringValue\":\"" + STATION_CODE + "\"}," +
                "\"slot\":{\"integerValue\":\"" + String(slotNo) + "\"}," +
                "\"kind\":{\"stringValue\":\"" + kind + "\"}," +
                "\"payload\":{\"mapValue\":{\"fields\":{" + payload + "}}}," +
                (cmd[0] ? "\"cmd\":{\"stringValue\":\"" + String(cmd) + "\"}," : String("")) +
                "\"created_at\":{\"integerValue\":\"" + created + "\"}}}";
  firestoreWrite("POST", firestorePath("/device_events"), body);

  if (strcmp(kind, "theft") == 0) {
    String tbody = String("{\"fields\":{") +
                   "\"station\":{\"stringValue\":\"" + STATION_CODE + "\"}," +
                   "\"slot\":{\"integerValue\":\"" + String(slotNo) + "\"}," +
                   "\"uid\":{\"stringValue\":\"" + extra + "\"}," +
                   "\"created_at\":{\"integerValue\":\"" + created + "\"}}}";
    firestoreWrite("POST", firestorePath("/theft_logs"), tbody);
  }

  if (strcmp(kind, "rfid") == 0 && extra.length()) {
    String uid = extra;
    uid.replace(":", "");
    String ubody = String("{\"fields\":{\"tag_uid\":{\"stringValue\":\"") + uid + "\"}," +
                   "\"updated_at\":{\"integerValue\":\"" + created + "\"}}}";
    firestoreWrite("PATCH", firestorePath(String("/umbrellas/") + STATION_CODE + "-" + String(slotNo) +
                   "?updateMask.fieldPaths=tag_uid&updateMask.fieldPaths=updated_at"), ubody);
  }
}

// 네트워크 전송은 센서 루프 사이로 미룬다. 한 번에 하나만 보내 문을 연 직후 IR이 멈추지 않게 한다.
const uint8_t NETQ = 8;
String doneQ[NETQ];
uint8_t doneHead = 0, doneLen = 0;
unsigned long doneRetryAfter = 0;
struct EvItem {
  uint8_t slot;
  char kind[12];
  char extra[40];
  char cmd[32];
  char phase[8];
  unsigned long moveMs;
  unsigned long startMs;
};
EvItem evQ[NETQ];
uint8_t evHead = 0, evLen = 0;

void clipCopy(char* dst, size_t n, const char* src) {
  size_t i = 0;
  if (!src) { dst[0] = 0; return; }
  for (; src[i] && i + 1 < n; i++) dst[i] = src[i];
  dst[i] = 0;
}

void enqueueEvent(const Slot& s, const char* kind, const String& extra) {
  // 센서 처리는 다른 HTTPS 응답을 기다리는 중에도 불린다. 여기서 바로 보내지 않고 가장 오래된 것을 버린다.
  if (evLen >= NETQ) {
    evHead = (evHead + 1) % NETQ;
    evLen--;
  }
  EvItem& e = evQ[(evHead + evLen) % NETQ];
  e.slot = s.id;
  clipCopy(e.kind, sizeof e.kind, kind);
  clipCopy(e.extra, sizeof e.extra, extra.c_str());
  clipCopy(e.cmd, sizeof e.cmd, s.cmd.c_str());
  e.phase[0] = 0;
  e.moveMs = 0;
  e.startMs = 0;
  evLen++;
}

/** 모터가 끝난 뒤 호출한다. HTTP는 여기서 열지 않고 루프의 flush 에 맡긴다. */
void reportServo(const Slot& s, const char* action, const char* phase, unsigned long moveMs, unsigned long startMs) {
  const unsigned long since = startMs ? (millis() - startMs) : 0;
  if (!isWired()) {
    if (evLen >= NETQ) {
      evHead = (evHead + 1) % NETQ;
      evLen--;
    }
    EvItem& e = evQ[(evHead + evLen) % NETQ];
    e.slot = s.id;
    clipCopy(e.kind, sizeof e.kind, "servo");
    clipCopy(e.extra, sizeof e.extra, action);
    clipCopy(e.cmd, sizeof e.cmd, s.cmd.c_str());
    clipCopy(e.phase, sizeof e.phase, phase);
    e.moveMs = moveMs;
    e.startMs = startMs;
    evLen++;
    return;
  }
  Serial.print("EVENT SERVO ");
  Serial.print(s.id);
  Serial.print(' ');
  Serial.print(action);
  Serial.print(' ');
  Serial.print(phase);
  Serial.print(' ');
  Serial.print(moveMs);
  Serial.print(' ');
  Serial.print(since);
  printCmdToken(s);
  Serial.println();
}

bool doneQueued(const String& id) {
  for (uint8_t i = 0; i < doneLen; i++) {
    if (doneQ[(doneHead + i) % NETQ] == id) return true;
  }
  return false;
}

bool enqueueDone(const String& id) {
  if (!id.length()) return false;
  if (doneQueued(id)) return true;
  if (doneLen >= NETQ) return markCommandDone(id);
  doneQ[(doneHead + doneLen) % NETQ] = id;
  doneLen++;
  return true;
}

bool flushOneNet() {
  const bool doneDue = doneLen && !(doneRetryAfter && millis() - doneRetryAfter < 800);
  if (!evLen && !doneDue) return false;
  // 끊긴 동안 보내면 이벤트는 실패한 채 버려진다. 다시 붙을 때까지 줄에 둔다.
  if (WiFi.status() != WL_CONNECTED) return false;
  if (evLen) {
    EvItem e = evQ[evHead];
    evHead = (evHead + 1) % NETQ;
    evLen--;
    const unsigned long since = e.startMs ? (millis() - e.startMs) : 0;
    reportEventFirebase(e.slot, e.cmd, e.kind, String(e.extra), e.phase[0] ? e.phase : nullptr, e.moveMs, since);
    return true;
  }
  if (!markCommandDone(doneQ[doneHead])) {
    doneRetryAfter = millis();
    return true;
  }
  doneRetryAfter = 0;
  doneHead = (doneHead + 1) % NETQ;
  doneLen--;
  return true;
}

/** stations/{code} 하트비트 — 장치 화면 / 앱의 "보드 온라인" 판단 (+ IR 스냅샷) */
bool reportPresence() {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (!firebaseLogin()) return false;
  IPAddress ip = WiFi.localIP();
  // IR 엣지 기록(lastIr)은 pollIrEdges만 바꾼다. 여기서 덮으면 그 사이 변화가 로그에서 사라진다.
  const bool ir1 = irPresent(slots[0]);
  const bool ir2 = irPresent(slots[1]);
  String body = String("{\"fields\":{") +
                "\"code\":{\"stringValue\":\"" + STATION_CODE + "\"}," +
                "\"last_seen\":{\"integerValue\":\"" + epochMsString() + "\"}," +
                "\"link\":{\"stringValue\":\"wifi\"}," +
                "\"wifi_rssi\":{\"integerValue\":\"" + String((long)WiFi.RSSI()) + "\"}," +
                "\"wifi_ip\":{\"stringValue\":\"" + String(ip[0]) + "." + ip[1] + "." + ip[2] + "." + ip[3] + "\"}," +
                "\"ir1\":{\"booleanValue\":" + String(ir1 ? "true" : "false") + "}," +
                "\"ir2\":{\"booleanValue\":" + String(ir2 ? "true" : "false") + "}," +
                "\"rfid1\":{\"stringValue\":\"" + rfidSeen[0] + "\"}," +
                "\"rfid2\":{\"stringValue\":\"" + rfidSeen[1] + "\"}," +
                "\"mcu_ok\":{\"booleanValue\":true}}}";
  bool ok = firestoreWrite("PATCH", firestorePath(String("/stations/") + STATION_CODE +
                 "?updateMask.fieldPaths=code&updateMask.fieldPaths=last_seen&updateMask.fieldPaths=link" +
                 "&updateMask.fieldPaths=wifi_rssi&updateMask.fieldPaths=wifi_ip" +
                 "&updateMask.fieldPaths=ir1&updateMask.fieldPaths=ir2" +
                 "&updateMask.fieldPaths=rfid1&updateMask.fieldPaths=rfid2&updateMask.fieldPaths=mcu_ok"), body);
  if (ok) lastPresenceMs = millis();
  return ok;
}

/** IR 엣지: HTTPS 하지 않고 플래그만 — 명령 폴링을 막지 않음 */
void pollIrEdges() {
  serviceRfidLatch();
  const bool ir1 = irPresent(slots[0]);
  const bool ir2 = irPresent(slots[1]);
  if (!irEdgeInit) {
    lastIr1 = ir1;
    lastIr2 = ir2;
    irEdgeInit = true;
    return;
  }
  if (ir1 == lastIr1 && ir2 == lastIr2) return;
  if (millis() - lastIrReportMs < IR_REPORT_MIN_MS) return;
  lastIrReportMs = millis();

  if (ir1 != lastIr1) {
    Serial.print("[IR] edge slot1 ");
    Serial.println(ir1 ? "present" : "empty");
    if (isWired()) { Serial.print("EVENT IR 1 "); Serial.println(ir1 ? "1" : "0"); }
  }
  if (ir2 != lastIr2) {
    Serial.print("[IR] edge slot2 ");
    Serial.println(ir2 ? "present" : "empty");
    if (isWired()) { Serial.print("EVENT IR 2 "); Serial.println(ir2 ? "1" : "0"); }
  }
  lastIr1 = ir1;
  lastIr2 = ir2;
  presenceDirty = true;  // stations.ir1/ir2 만 빠르게 PATCH
}

void reportSenseIr(Slot& s) {
  const bool present = irPresent(s);
  Serial.print("[IR] slot "); Serial.print(s.id);
  Serial.println(present ? " present" : " empty");
  if (isWired()) {
    Serial.print("EVENT IR "); Serial.print(s.id); Serial.print(" ");
    Serial.println(present ? "1" : "0");
    return;
  }
  // 즉시 PATCH 하지 않고 dirty — 명령 폴링과 경합하지 않음
  presenceDirty = true;
}

void startSenseRfid(Slot& s) {
  s.senseRfid = true;
  s.senseRfidAt = millis();
  Serial.print("[RFID] sense window 15s slot "); Serial.println(s.id);
}

/** 대기 명령 1건 처리. true = 서보를 열어 문 감시 시작 → 추가 HTTPS 중단 */
bool handleOneCommand(const String& resp, int docPos, int docEnd) {
  String fullName = jsonString(resp, "name", docPos);
  const String docId = fullName.substring(fullName.lastIndexOf('/') + 1);
  if (!docId.length()) return false;
  // done을 쓰기 전까지 같은 명령이 폴링에 계속 나온다. 처리는 끝났으니 다시 보지 않는다.
  if (doneQueued(docId)) return false;
  const int slotNo = fieldValue(resp, "slot", "integerValue", docPos, docEnd).toInt();
  const String action = fieldValue(resp, "action", "stringValue", docPos, docEnd);
  const bool isReturn = action == "open_return";
  const bool senseIr = action == "sense_ir";
  const bool senseRfid = action == "sense_rfid";
  const unsigned long createdSec = msStringToSec(fieldValue(resp, "created_at", "integerValue", docPos, docEnd));
  const unsigned long nowSec = nowEpochSec();

  Serial.print("[CMD] id="); Serial.print(docId);
  Serial.print(" slot="); Serial.print(slotNo);
  Serial.print(" "); Serial.println(action);

  Slot* s = slotByNo(slotNo);
  if (!s) {
    Serial.println("[CMD] invalid slot → done");
    enqueueDone(docId);
    return false;
  }
  if (nowSec && createdSec) {
    long ageS = (long)nowSec - (long)createdSec;
    Serial.print("[CMD] now="); Serial.print(nowSec);
    Serial.print(" created="); Serial.print(createdSec);
    Serial.print(" age_s="); Serial.println(ageS);
    if (ageS > (long)CMD_MAX_AGE_S) {
      Serial.println("[CMD] stale (>20s) → done without opening");
      enqueueDone(docId);
      return false;
    }
  }
  if (commandAlreadyRan(docId)) {  // 같은 응답이 한 번 더 파싱돼도 문을 다시 열지 않는다
    enqueueDone(docId);
    return false;
  }
  rememberCommand(docId);
  if (senseIr) {
    presenceDirty = true;
    enqueueDone(docId);
    return false;
  }
  if (senseRfid) {
    startSenseRfid(*s);
    enqueueDone(docId);
    return false;
  }
  if (action == "test_open" || action == "test_close") {
    Serial.print(action == "test_open" ? "[CMD] test open slot " : "[CMD] test close slot ");
    Serial.println(s->id);
    testServo(*s, action == "test_open", docId);
    enqueueDone(docId);
    return true;  // 다른 슬롯 명령은 다음 폴링으로 넘긴다
  }
  if (action != "open" && action != "open_return") {
    Serial.println("[CMD] unknown action → done");
    enqueueDone(docId);
    return false;
  }
  if (s->door != DOOR_IDLE) {
    Serial.println("[CMD] slot busy → done without reopen");
    enqueueDone(docId);
    return false;
  }
  Serial.print("[CMD] move slot "); Serial.println(s->id);
  executeCommand(*s, isReturn, docId);
  enqueueDone(docId);
  presenceDirty = true;
  return true;  // 이번 폴링에서는 이 슬롯만 움직인다
}

/** station==STATION_CODE && done==0 — presence HTTPS 없이 명령만 (서보 지연 제거) */
void pollCommands() {
  ensureWifi();
  if (WiFi.status() != WL_CONNECTED) { logThrottled("[POLL] WiFi 끊김", lastPollFailLogMs); return; }
  if (!firebaseLogin()) { logThrottled("[POLL] Auth 실패", lastPollFailLogMs); return; }

  String body = String("{\"structuredQuery\":{\"from\":[{\"collectionId\":\"commands\"}],") +
                "\"where\":{\"compositeFilter\":{\"op\":\"AND\",\"filters\":[" +
                "{\"fieldFilter\":{\"field\":{\"fieldPath\":\"station\"},\"op\":\"EQUAL\",\"value\":{\"stringValue\":\"" + STATION_CODE + "\"}}}," +
                "{\"fieldFilter\":{\"field\":{\"fieldPath\":\"done\"},\"op\":\"EQUAL\",\"value\":{\"integerValue\":\"0\"}}}]}}," +
                "\"orderBy\":[{\"field\":{\"fieldPath\":\"created_at\"},\"direction\":\"ASCENDING\"}],\"limit\":3}}";
  String resp;
  const String path = firestorePath(":runQuery");
  if (!httpsRequest("firestore.googleapis.com", "POST", path, body, idToken, resp, 3000)) {
    if (lastHttpStatus != 401 && lastHttpStatus != 403) return;
    if (!firebaseLogin(true)) return;
    if (!httpsRequest("firestore.googleapis.com", "POST", path, body, idToken, resp, 3000)) return;
  }
  // 응답을 끝까지 읽었으면 연결을 유지한다. 매번 TLS를 다시 하면 문 명령이 늦어진다.
  // 3건까지 받는다. 앞 명령이 아직 done 전이거나 오래된 sense/stale 이어도 같은 응답에서 다음 명령을 처리한다.
  int searchFrom = 0;
  for (int n = 0; n < 5; n++) {
    const int docPos = resp.indexOf("\"document\"", searchFrom);
    if (docPos < 0) break;
    const int nextDoc = resp.indexOf("\"document\"", docPos + 10);
    const int docEnd = nextDoc < 0 ? (int)resp.length() : nextDoc;
    searchFrom = docPos + 10;
    if (handleOneCommand(resp, docPos, docEnd)) break;
  }
}

// ---------- 메인 ----------
void setup() {
  rgbBegin();
  Serial.begin(9600);
  while (!Serial && (unsigned long)(millis() - rgbBootStart) < 3000) rgbService(20);
  rgbService(200);
  Serial.println("[BOOT] UmbrellaLocker v50 — rfid hold");

  for (int i = 0; i < 2; i++) {
    pinMode(IR_PINS[i], INPUT);
    if (ENABLE_SERVO) {
      pinMode(SERVO_PINS[i], OUTPUT);
      digitalWrite(SERVO_PINS[i], LOW);
      slots[i].angle = closedAngle(i);
    }
    slots[i].id = i + 1;
  }
  initAllReaders();

  if (ENABLE_WIFI && wifiConfigured()) {
    ensureWifi();
    rgbEnd();
    if (WiFi.status() == WL_CONNECTED) firebaseLogin(true);
  } else {
    rgbEnd();
    Serial.println("[BOOT] WiFi 미설정 — USB bridge 로만 동작");
  }
  printRfidStatus(0);
  printRfidStatus(1);
  Serial.print("[BOOT] ready station="); Serial.println(STATION_CODE);
}

#if defined(SENSOR_FUZZ)
#include <stdio.h>
extern "C" {
struct SensorFuzzStats {
  uint32_t polls, falseUid, missHeld, falseClear, stuck, irBad, recoverFail, contention;
};
void fuzzSetQuiet(int on);
void fuzzSetCard(int slot, uint32_t uid);
void fuzzSetIr(int slot, int present);
void fuzzSetMiss(int slot, int thousandths);
void fuzzGlitch(int slot);
int fuzzContentionCount(int slot);
void fuzzNearWrap();
}
static String fuzzUid(uint32_t uid) {
  char b[16];
  snprintf(b, sizeof b, "%02X:%02X:%02X:%02X",
    (unsigned)((uid >> 24) & 255), (unsigned)((uid >> 16) & 255),
    (unsigned)((uid >> 8) & 255), (unsigned)(uid & 255));
  return String(b);
}
extern "C" void runSensorFuzz(uint32_t n) {
  fuzzSetQuiet(1);
  uint32_t falseUid = 0, missHeld = 0, falseClear = 0, stuck = 0, irBad = 0, recoverFail = 0;
  bool held[2] = { false, false };
  bool cardOnSlot[2] = { false, false };
  uint32_t uidOn[2] = { 0, 0 };
  int missOn[2] = { 0, 0 };
  unsigned long goneAt[2] = { 0, 0 };
  uint8_t gonePolls[2] = { 0, 0 };
  bool sawWhileNoisy[2] = { false, false };
  bool stucked[2] = { false, false };
  auto applySlot = [&](int i, bool on, uint32_t uid, int miss) {
    cardOnSlot[i] = on;
    uidOn[i] = on ? uid : 0;
    missOn[i] = miss;
    fuzzSetMiss(i + 1, miss);
    fuzzSetCard(i + 1, on ? uid : 0);
    if (!on) {
      if (!goneAt[i]) { goneAt[i] = millis(); gonePolls[i] = 0; }
    } else {
      goneAt[i] = 0;
      gonePolls[i] = 0;
    }
  };
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t trial = i / 1000u;
    const uint32_t phase = i % 1000u;
    const bool noisy = (trial % 7u) == 3u;
    const bool glitch = (trial % 11u) == 5u && phase == 120u;
    const bool wrap = (trial % 17u) == 2u && phase == 0u;
    if (phase == 0u) {
      stucked[0] = stucked[1] = false;
      if (wrap) fuzzNearWrap();
      const uint32_t u1 = 0xA1000000u | (trial & 0xFFFFu);
      const uint32_t u2 = 0xB2000000u | ((trial * 17u) & 0xFFFFu);
      applySlot(0, true, u1, noisy ? 100 : 0);
      applySlot(1, true, u2, noisy ? 100 : 0);
      sawWhileNoisy[0] = sawWhileNoisy[1] = false;
      fuzzSetIr(1, false);
      fuzzSetIr(2, false);
    } else if (phase == 400u) {
      applySlot(0, false, 0, 0);
    } else if (phase == 700u) {
      applySlot(1, false, 0, 0);
    } else if (phase == 820u) {
      fuzzSetIr(1, true);
    } else if (phase == 860u) {
      fuzzSetIr(1, false);
      fuzzSetIr(2, true);
    } else if (phase == 900u) {
      fuzzSetIr(2, false);
    } else if (phase == 940u) {
      applySlot(1, true, 0xC3000000u | (trial & 0xFFFFu), 0);
    }
    serviceClosedServos();
    for (Slot& s : slots) handleReader(s);
    serviceClosedServos();
    if ((i % 20u) == 0u) serviceReaders();
    if (phase == 821u || phase == 861u || phase == 901u) {
      delay(20);
      pollIrEdges();
      delay(20);
      pollIrEdges();
      if (lastIr1 != irPresent(slots[0]) || lastIr2 != irPresent(slots[1])) irBad++;
    } else {
      pollIrEdges();
    }
    delay(1);
    for (int s = 0; s < 2; s++) {
      const String& got = rfidSeen[s];
      if (cardOnSlot[s] && missOn[s] == 0) {
        if (got != fuzzUid(uidOn[s])) missHeld++;
        else held[s] = true;
      } else if (cardOnSlot[s]) {
        if (got == fuzzUid(uidOn[s])) {
          sawWhileNoisy[s] = true;
          held[s] = true;
        } else if (!got.length() && held[s]) falseClear++;
      } else {
        if (gonePolls[s] < 255) gonePolls[s]++;
        if (!stucked[s] && got.length() && goneAt[s] && millis() - goneAt[s] > 3000UL) {
          stuck++;
          stucked[s] = true;
        }
        if (!got.length()) held[s] = false;
      }
    }
    if (phase == 399u && noisy) {
      if (!sawWhileNoisy[0] || !sawWhileNoisy[1]) missHeld++;
    }
    if (glitch) {
      fuzzGlitch(1);
      fuzzGlitch(2);
      bool back = false;
      for (int k = 0; k < 40 && !back; k++) {
        serviceReaders();
        for (Slot& s : slots) handleReader(s);
        delay(20);
        back = rfidSeen[0] == fuzzUid(uidOn[0]) && rfidSeen[1] == fuzzUid(uidOn[1]);
      }
      if (!back) recoverFail++;
    }
  }
  const uint32_t cont = (uint32_t)(fuzzContentionCount(1) + fuzzContentionCount(2));
  printf("== sensor fuzz polls=%u falseUid=%u missHeld=%u falseClear=%u stuck=%u irBad=%u recoverFail=%u contention=%u\n",
         n, falseUid, missHeld, falseClear, stuck, irBad, recoverFail, cont);
  fflush(stdout);
}
#endif

void loop() {
  showLed();
  pollSerial();
  updateLinkMode();
  // 서보 펄스 전에 두 리더를 읽는다. 펄스 직후 첫 리더(1번)만 놓치는 것을 막는다.
  for (Slot& s : slots) {
    updateWatch(s, true);
    handleReader(s);
  }
  serviceClosedServos();
  serviceReaders();
  pollIrEdges();
  serviceTheft();
  refreshTags();
  if (!isWired() && millis() - lastPollMs >= 20) {
    pollCommands();
    lastPollMs = millis();
    serviceDoors();  // 폴링 HTTPS 동안 닫을 때가 된 문은 바로 닫는다
  }
  if (isWired()) return;

  pollIrEdges();  // 하트비트에 실을 IR 변화를 먼저 엣지로 기록한다
  const bool heartbeatLate = millis() - lastPresenceMs >= 6000;
  if ((presenceDirty || heartbeatLate) && millis() - lastPresenceMs >= 1500 &&
      millis() - lastPresenceTryMs >= 1500) {
    lastPresenceTryMs = millis();
    const bool retrySensor = presenceDirty;
    presenceDirty = false;
    if (!reportPresence()) {
      if (retrySensor) presenceDirty = true;
      logThrottled("[HB] fail", lastHbFailLogMs);
    }
    serviceDoors();
  }
  flushOneNet();
}
