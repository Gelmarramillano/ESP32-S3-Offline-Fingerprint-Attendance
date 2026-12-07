#include <Adafruit_Fingerprint.h>
#include <DFRobotDFPlayerMini.h>
#include <RTClib.h>
#include <SD.h>
#include <SPI.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <cstdio>
#include <cstring>

// Episode 14 hardware.
constexpr int FINGERPRINT_RX = 13;
constexpr int FINGERPRINT_TX = 8;
constexpr int PLAYER_RX = 17;
constexpr int PLAYER_TX = 18;
constexpr int RELAY_PIN = 10;
constexpr int BUZZER_PIN = 11;

// Episode 15 hardware.
constexpr int RTC_SDA = 1;
constexpr int RTC_SCL = 2;
constexpr int SD_SCK = 12;
constexpr int SD_MISO = 4;
constexpr int SD_MOSI = 16;
constexpr int SD_CS = 9;

constexpr bool SET_RTC_ON_UPLOAD = false;

constexpr uint8_t PLAYER_VOLUME = 30;
constexpr uint16_t DENIED_TRACK = 1;
constexpr uint16_t TIME_IN_TRACK = 2;
constexpr uint16_t TIME_OUT_TRACK = 3;
constexpr uint16_t RETRY_TRACK = 4;

constexpr unsigned long UNLOCK_MS = 3000;
constexpr unsigned long BEEP_MS = 250;
constexpr unsigned long RETRY_WINDOW_MS = 10000;

constexpr char LEGACY_LOG_PATH[] = "/ATTENDANCE.CSV";
constexpr char LEGACY_CSV_HEADER[] = "Timestamp,FingerprintID,Action";
constexpr char LOG_PATH[] = "/ATTENDANCE_NAMED.CSV";
constexpr char CSV_HEADER[] = "Timestamp,FingerprintID,Name,Action";

struct AttendanceUser {
  uint16_t id;
  const char* name;
  bool clockedIn;
};

AttendanceUser users[] = {
    {1, "GELMAR TECH LAB", false},
    {2, "GELMAR TECH LAB", false},
    {3, "GELMAR TECH LAB", false},
};

AttendanceUser* findUser(uint16_t id);
bool saveAttendance(const AttendanceUser& user, const char* action);
void recordAndUnlock(AttendanceUser& user);

HardwareSerial fingerprintSerial(2);
HardwareSerial playerSerial(1);
Adafruit_Fingerprint finger(&fingerprintSerial);
DFRobotDFPlayerMini player;
RTC_DS3231 rtc;

U8G2_SSD1309_128X64_NONAME0_F_4W_SW_SPI oled(
    U8G2_R0, 14, 15, 6, 7, 5);  // SCK, MOSI, CS, DC, RESET

bool systemReady = false;
bool playerReady = false;
bool waitForLift = false;
bool retryPending = false;
unsigned long firstNoMatchAt = 0;

AttendanceUser* findUser(uint16_t id) {
  for (AttendanceUser& user : users) {
    if (user.id == id) return &user;
  }
  return nullptr;
}

void drawCentered(const char* text, int baseline) {
  oled.setFont(u8g2_font_8x13B_tf);
  if (oled.getStrWidth(text) > oled.getDisplayWidth()) {
    oled.setFont(u8g2_font_7x13B_tf);
  }

  int x = (oled.getDisplayWidth() - oled.getStrWidth(text)) / 2;
  oled.drawStr(x < 0 ? 0 : x, baseline, text);
}

void showMessage(const char* message) {
  oled.clearBuffer();
  oled.setFontPosBaseline();
  drawCentered(message, 37);
  oled.sendBuffer();
}

void showAttendance(const char* name, const char* action) {
  oled.clearBuffer();
  oled.setFontPosBaseline();
  drawCentered(name, 24);
  drawCentered(action, 49);
  oled.sendBuffer();
}

void beep() {
  digitalWrite(BUZZER_PIN, HIGH);
  delay(BEEP_MS);
  digitalWrite(BUZZER_PIN, LOW);
}

void playVoice(uint16_t track) {
  if (playerReady) {
    player.playMp3Folder(track);
  }
}

bool restoreLog(const char* path, const char* expectedHeader, bool hasName) {
  if (!SD.exists(path)) return true;

  File log = SD.open(path, FILE_READ);
  if (!log) return false;
  if (log.size() == 0) {
    log.close();
    return true;
  }

  char line[128];
  size_t length = log.readBytesUntil('\n', line, sizeof(line) - 1);
  line[length] = '\0';
  if (length > 0 && line[length - 1] == '\r') {
    line[length - 1] = '\0';
  }

  if (strcmp(line, expectedHeader) != 0) {
    log.close();
    return false;
  }

  const char* rowFormat = hasName
      ? "%19[^,],%u,%*[^,],%8[^\r\n]%n"
      : "%19[^,],%u,%8[^\r\n]%n";

  while (log.available()) {
    length = log.readBytesUntil('\n', line, sizeof(line) - 1);
    line[length] = '\0';
    if (length > 0 && line[length - 1] == '\r') {
      line[--length] = '\0';
    }

    char timestamp[20];
    unsigned int id;
    char action[9];
    int consumed = 0;

    if (sscanf(line, rowFormat, timestamp, &id, action, &consumed) != 3 ||
        id > UINT16_MAX || consumed != static_cast<int>(length)) {
      log.close();
      return false;
    }

    bool isTimeIn = strcmp(action, "TIME IN") == 0;
    if (!isTimeIn && strcmp(action, "TIME OUT") != 0) {
      log.close();
      return false;
    }

    AttendanceUser* user = findUser(static_cast<uint16_t>(id));
    if (user) {
      user->clockedIn = isTimeIn;
    }
  }

  log.close();
  return true;
}

bool restoreAttendanceState() {
  return restoreLog(LEGACY_LOG_PATH, LEGACY_CSV_HEADER, false) &&
         restoreLog(LOG_PATH, CSV_HEADER, true);
}

bool saveAttendance(const AttendanceUser& user, const char* action) {
  char timestamp[] = "YYYY-MM-DD hh:mm:ss";
  rtc.now().toString(timestamp);

  char row[128];
  int length = snprintf(row, sizeof(row), "%s,%u,%s,%s\r\n",
                        timestamp, static_cast<unsigned int>(user.id),
                        user.name, action);
  if (length < 0 || length >= static_cast<int>(sizeof(row))) {
    return false;
  }

  File log = SD.open(LOG_PATH, FILE_APPEND);
  if (!log) return false;

  bool saved = true;
  if (log.size() == 0) {
    saved = log.println(CSV_HEADER) == strlen(CSV_HEADER) + 2;
  }
  if (saved) {
    saved = log.print(row) == static_cast<size_t>(length);
  }

  log.flush();
  log.close();

  if (saved) {
    Serial.print("Saved: ");
    Serial.print(row);
  }
  return saved;
}

void recordAndUnlock(AttendanceUser& user) {
  retryPending = false;

  bool clockingIn = !user.clockedIn;
  const char* action = clockingIn ? "TIME IN" : "TIME OUT";

  if (rtc.lostPower()) {
    showMessage("RTC TIME ERROR");
    Serial.println("Set the DS3231 time before logging attendance.");
    systemReady = false;
    return;
  }

  if (!saveAttendance(user, action)) {
    showMessage("SD WRITE ERROR");
    Serial.println("Attendance write failed. Check the card and restart.");
    systemReady = false;
    return;
  }

  user.clockedIn = clockingIn;
  showAttendance(user.name, action);

  digitalWrite(RELAY_PIN, HIGH);
  unsigned long unlockedAt = millis();

  beep();
  playVoice(clockingIn ? TIME_IN_TRACK : TIME_OUT_TRACK);

  while (millis() - unlockedAt < UNLOCK_MS) {
    delay(5);
  }
  digitalWrite(RELAY_PIN, LOW);
}

void denyAccess() {
  retryPending = false;
  showMessage("ACCESS DENIED");
  beep();
  delay(120);
  beep();
  playVoice(DENIED_TRACK);
  delay(1000);
}

void promptRetry() {
  showMessage("TRY AGAIN");
  playVoice(RETRY_TRACK);
  delay(1500);
}

void setup() {
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, LOW);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  Serial.begin(115200);
  oled.begin();
  showMessage("STARTING");
  delay(1000);

  Wire.begin(RTC_SDA, RTC_SCL);
  if (!rtc.begin(&Wire)) {
    showMessage("RTC NOT FOUND");
    Serial.println("Check DS3231 wiring on GPIO1 and GPIO2.");
    return;
  }

  if (SET_RTC_ON_UPLOAD || rtc.lostPower()) {
    rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
    Serial.println("RTC set from sketch compile time.");
  }

  char timestamp[] = "YYYY-MM-DD hh:mm:ss";
  rtc.now().toString(timestamp);
  Serial.print("RTC time: ");
  Serial.println(timestamp);

  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, SPI, 1000000)) {
    showMessage("SD CARD ERROR");
    Serial.println("Check the FAT32 card and SPI wiring.");
    return;
  }

  if (!restoreAttendanceState()) {
    showMessage("CSV READ ERROR");
    Serial.println("Check ATTENDANCE.CSV and ATTENDANCE_NAMED.CSV.");
    return;
  }

  fingerprintSerial.begin(57600, SERIAL_8N1,
                          FINGERPRINT_RX, FINGERPRINT_TX);
  delay(300);
  if (!finger.verifyPassword()) {
    showMessage("READER ERROR");
    Serial.println("Check AS608 wiring on GPIO13 and GPIO8.");
    return;
  }

  playerSerial.begin(9600, SERIAL_8N1, PLAYER_RX, PLAYER_TX);
  playerReady = player.begin(playerSerial);
  if (playerReady) {
    player.volume(PLAYER_VOLUME);
  } else {
    Serial.println("DFPlayer unavailable. Attendance logging is ready.");
  }

  systemReady = true;
  Serial.println("Offline attendance ready.");
  showMessage("PLACE YOUR FINGER");
}

void loop() {
  delay(80);
  if (!systemReady) return;

  if (retryPending && millis() - firstNoMatchAt >= RETRY_WINDOW_MS) {
    retryPending = false;
  }

  uint8_t result = finger.getImage();

  if (waitForLift) {
    if (result == FINGERPRINT_NOFINGER) {
      waitForLift = false;
      showMessage("PLACE YOUR FINGER");
    }
    return;
  }

  if (result == FINGERPRINT_NOFINGER) return;

  waitForLift = true;

  if (result == FINGERPRINT_OK) {
    result = finger.image2Tz();
    if (result == FINGERPRINT_OK) {
      result = finger.fingerFastSearch();
    }
  }

  if (result == FINGERPRINT_OK) {
    AttendanceUser* user = findUser(finger.fingerID);
    if (user) {
      recordAndUnlock(*user);
    } else {
      denyAccess();
    }
  } else if (result == FINGERPRINT_NOTFOUND) {
    if (retryPending && millis() - firstNoMatchAt < RETRY_WINDOW_MS) {
      denyAccess();
    } else {
      retryPending = true;
      firstNoMatchAt = millis();
      promptRetry();
    }
  } else {
    promptRetry();
  }
}
