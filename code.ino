#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <DHT.h>
#include <Firebase_ESP_Client.h>

// ไลบรารีสำหรับปิดระบบตัดไฟตก (Brownout Detector)
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// โหลดไฟล์เสริมของไลบรารี Firebase และไฟล์รหัสผ่าน
#include "addons/TokenHelper.h"
#include "addons/RTDBHelper.h"
#include "secrets.h"

// ==========================================
// 1. กำหนดขา GPIO และตั้งค่าเซนเซอร์
// ==========================================
#define PIR_PIN   27  // Digital Input สำหรับ PIR
#define LDR_PIN   32  // Analog Input (ADC1) สำหรับ LDR
#define DHT_PIN   18  // Digital สำหรับ DHT11
#define DHT_TYPE  DHT11

DHT dht(DHT_PIN, DHT_TYPE);

// ==========================================
// 2. ตั้งค่า ESP-NOW (ส่งไปหา Node 2)
// ==========================================
uint8_t node2MacAddress[] = {0x80, 0xB5, 0x4E, 0xC3, 0x14, 0xD0};

typedef struct __attribute__((packed)) {
  int32_t pir;
  float ldr_percent;
  float temp;
  float hum;
} Node1Packet;

// ตัวแปรสำหรับ Firebase
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;

unsigned long previousMillis = 0;
const long interval = 2000; // อ่านเซนเซอร์และส่ง ESP-NOW ทุกๆ 2 วินาที
unsigned long previousFirebaseMillis = 0;
const long firebaseInterval = 5000; // ส่งขึ้น Firebase ทุกๆ 5 วินาที (ลดภาระ Wi-Fi)
bool signupOK = false;

void setup() {
  // ปิดระบบแจ้งเตือนไฟตกเป็นคำสั่งแรกสุด ก่อนเปิดใช้งาน Wi-Fi
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

  Serial.begin(115200);
  delay(500); // รอให้แรงดันไฟเลี้ยงนิ่ง

  pinMode(PIR_PIN, INPUT);
  dht.begin();

  // 1. ตั้งโหมดและปรับกำลังส่ง Wi-Fi ให้พอดี (15dBm เสถียรกว่า 5dBm และไม่ดึงกระแสสูงสุดเท่า 19.5dBm)
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_15dBm);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting to Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    Serial.print(".");
    delay(300);
  }
  Serial.println();
  Serial.print("Connected with IP: ");
  Serial.print(WiFi.localIP());
  Serial.printf(" | RSSI: %d dBm\n", WiFi.RSSI());

  // 2. ตั้งค่า ESP-NOW (ทำหลังต่อ Wi-Fi เพื่อให้ใช้ Channel เดียวกับ Router)
  if (esp_now_init() != ESP_OK) {
    Serial.println("Error initializing ESP-NOW");
  } else {
    esp_now_peer_info_t peerInfo = {};
    memcpy(peerInfo.peer_addr, node2MacAddress, 6);
    peerInfo.channel = 0; // ใช้ Channel เดียวกับ Wi-Fi STA ที่เกาะอยู่
    peerInfo.encrypt = false;

    if (esp_now_add_peer(&peerInfo) != ESP_OK) {
      Serial.println("Failed to add ESP-NOW peer");
    } else {
      Serial.println("ESP-NOW Peer Added!");
    }
  }

  // 3. ตั้งค่า Firebase
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;

  // ล็อกอินแบบ Anonymous (ต้องเปิด Anonymous Sign-in ใน Firebase Authentication)
  if (Firebase.signUp(&config, &auth, "", "")) {
    Serial.println("Firebase SignUp OK");
    signupOK = true;
  } else {
    Serial.printf("Firebase SignUp Failed: %s\n", config.signer.signupError.message.c_str());
  }

  config.token_status_callback = tokenStatusCallback;
  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);

  Serial.println("System Initialized: Reading PIR, LDR, DHT11 & Sending to ESP-NOW + Firebase...");
  Serial.println("------------------------------------------------------------------");
}

void loop() {
  int pirState = digitalRead(PIR_PIN);

  unsigned long currentMillis = millis();
  if (currentMillis - previousMillis >= interval) {
    previousMillis = currentMillis;

    // คำนวณค่าแสง
    int ldrRaw = analogRead(LDR_PIN);
    int ldrInverted = 4095 - ldrRaw;
    float lightPercent = (ldrInverted / 4095.0) * 100.0;

    // อ่านค่าความชื้นและอุณหภูมิ
    float humidity = dht.readHumidity();
    float temperature = dht.readTemperature();

    if (isnan(humidity) || isnan(temperature)) {
      Serial.println("[ERROR] Failed to read from DHT11 sensor!");
      return;
    }

    // แสดงผลออกทาง Serial Monitor
    Serial.printf("PIR: %s | LDR: %d (%.1f%%) | Temp: %.2f °C | Humidity: %.2f %%\n",
                  (pirState == HIGH ? "DETECTED" : "CLEAR"),
                  ldrInverted,
                  lightPercent,
                  temperature,
                  humidity);

    // ส่งข้อมูลผ่าน ESP-NOW ไปยัง Node 2
    Node1Packet pkt;
    pkt.pir = pirState;
    pkt.ldr_percent = round(lightPercent * 10) / 10.0f;
    pkt.temp = round(temperature * 100) / 100.0f;
    pkt.hum = round(humidity * 100) / 100.0f;

    esp_err_t espNowRes = esp_now_send(node2MacAddress, (uint8_t *)&pkt, sizeof(pkt));
    if (espNowRes == ESP_OK) {
      Serial.println(" -> [ESP-NOW] Sent to Node 2!");
    } else {
      Serial.printf(" -> [ESP-NOW ERROR] code=%d\n", espNowRes);
    }

    // ส่งข้อมูลขึ้น Firebase Realtime Database (ทุกๆ 5 วินาที แบบ Async ไม่ต้องรออ่าน payload กลับ)
    if (WiFi.status() == WL_CONNECTED && Firebase.ready() && signupOK &&
        (currentMillis - previousFirebaseMillis >= firebaseInterval)) {
      previousFirebaseMillis = currentMillis;

      FirebaseJson json;
      json.set("pir", pirState);
      json.set("ldr_raw", ldrInverted);
      json.set("ldr_percent", round(lightPercent * 10) / 10.0);
      json.set("temp", round(temperature * 100) / 100.0);
      json.set("hum", round(humidity * 100) / 100.0);

      if (Firebase.RTDB.setJSONAsync(&fbdo, "/live_status/Node_01", &json)) {
        Serial.println(" -> [Firebase] Data sent successfully!");
      } else {
        Serial.printf(" -> [Firebase ERROR] %s\n", fbdo.errorReason().c_str());
      }
    }
  }
}