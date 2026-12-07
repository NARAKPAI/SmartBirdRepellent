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

// โครงสร้างข้อมูลส่งเข้าคิวไปยัง Task ของ Firebase (ทำงานแยกแบบไม่บล็อก loop)
typedef struct {
  int32_t pir;
  int32_t ldr_raw;
  float ldr_percent;
  float temp;
  float hum;
} FirebasePayload;

QueueHandle_t firebaseQueue = nullptr;

// ค่าหน่วงเวลา (หน่วยเป็นมิลลิวินาที)
const unsigned long dhtInterval = 2000;      // DHT11 อ่านได้เร็วสุดทุก ~2 วินาที
const unsigned long espNowInterval = 2000;   // ส่ง ESP-NOW ปกติทุก 2 วินาที (และส่งทันทีเมื่อ PIR เปลี่ยน)
const unsigned long firebaseInterval = 1000; // ส่ง Firebase ปกติทุก 1 วินาที (และส่งทันทีเมื่อ PIR เปลี่ยน)
const unsigned long pirCooldownMs = 300;     // กันส่งถี่เกินไปหาก PIR สลับสถานะรัวๆ

unsigned long previousDhtMillis = 0;
unsigned long previousEspNowMillis = 0;
unsigned long previousFirebaseMillis = 0;
unsigned long lastPirTriggerMillis = 0;

int lastPirState = -1;
float lastTemp = 0.0f;
float lastHum = 0.0f;
bool firstDhtRead = true;
bool signupOK = false;

// ==========================================
// Task แยกสำหรับส่งข้อมูลขึ้น Firebase (ไม่บล็อกเซนเซอร์และ ESP-NOW)
// ==========================================
void firebaseTask(void *pvParameters) {
  FirebasePayload payload;
  FirebaseJson json;

  for (;;) {
    // รอรับข้อมูลล่าสุดจากคิว (ตื่นทุก 100ms เพื่อให้ Firebase.ready() รีเฟรช Token ได้ต่อเนื่อง)
    if (xQueueReceive(firebaseQueue, &payload, pdMS_TO_TICKS(100)) == pdTRUE) {
      if (WiFi.status() == WL_CONNECTED && signupOK && Firebase.ready()) {
        json.set("pir", payload.pir);
        json.set("ldr_raw", payload.ldr_raw);
        json.set("ldr_percent", round(payload.ldr_percent * 10) / 10.0);
        json.set("temp", round(payload.temp * 100) / 100.0);
        json.set("hum", round(payload.hum * 100) / 100.0);

        if (Firebase.RTDB.setJSONAsync(&fbdo, "/live_status/Node_01", &json)) {
          Serial.println(" -> [Firebase] Data sent successfully!");
        } else {
          Serial.printf(" -> [Firebase ERROR] %s\n", fbdo.errorReason().c_str());
        }
      }
    } else {
      // เรียก Firebase.ready() เป็นระยะเพื่อจัดการ Token อัตโนมัติ
      if (WiFi.status() == WL_CONNECTED && signupOK) {
        Firebase.ready();
      }
    }
  }
}

void setup() {
  // ปิดระบบแจ้งเตือนไฟตกเป็นคำสั่งแรกสุด ก่อนเปิดใช้งาน Wi-Fi
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

  Serial.begin(115200);
  delay(500); // รอให้แรงดันไฟเลี้ยงนิ่ง

  pinMode(PIR_PIN, INPUT);
  dht.begin();

  // 1. ตั้งโหมด Wi-Fi, ปิดโหมดประหยัดพลังงาน (ลด latency ลงมาก) และคุมกำลังส่งที่ 15dBm
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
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

  // 3. ตั้งค่า Firebase (ลด timeout และ response buffer เพื่อให้ตอบสนองเร็วขึ้น)
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  config.timeout.socketConnection = 3000;
  config.timeout.serverResponse = 3000;
  fbdo.setResponseSize(1024);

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

  // 4. สร้าง Queue ขนาด 1 ช่อง (เก็บเฉพาะค่าล่าสุดเสมอ) และสร้าง Task สำหรับส่ง Firebase
  firebaseQueue = xQueueCreate(1, sizeof(FirebasePayload));
  xTaskCreatePinnedToCore(
    firebaseTask,   // ฟังก์ชัน Task
    "FirebaseTask", // ชื่อ Task
    10240,          // Stack size (เผื่อ TLS/SSL)
    NULL,
    1,              // Priority
    NULL,
    1               // รันบน Core 1 (ปล่อย Core 0 ให้ Wi-Fi/ESP-NOW ทำงานเต็มที่)
  );

  Serial.println("System Initialized: Reading PIR, LDR, DHT11 & Sending to ESP-NOW + Firebase...");
  Serial.println("------------------------------------------------------------------");
}

void loop() {
  unsigned long currentMillis = millis();
  int pirState = digitalRead(PIR_PIN);

  // ตรวจสอบว่าสถานะ PIR เปลี่ยนแปลงหรือไม่ (พร้อม cooldown กันส่งรัวเกินไป)
  bool pirChanged = false;
  if (lastPirState == -1) {
    lastPirState = pirState;
  } else if (pirState != lastPirState &&
             (currentMillis - lastPirTriggerMillis >= pirCooldownMs)) {
    pirChanged = true;
    lastPirTriggerMillis = currentMillis;
    lastPirState = pirState;
  }

  // 1. อ่าน DHT11 ทุกๆ 2 วินาที (ตามขีดจำกัดของเซนเซอร์) และเก็บค่าล่าสุดที่ใช้ได้ไว้
  if (firstDhtRead || (currentMillis - previousDhtMillis >= dhtInterval)) {
    firstDhtRead = false;
    previousDhtMillis = currentMillis;
    float h = dht.readHumidity();
    float t = dht.readTemperature();
    if (!isnan(h) && !isnan(t)) {
      lastHum = h;
      lastTemp = t;
    } else {
      Serial.println("[WARN] Failed to read from DHT11, using last valid values.");
    }
  }

  bool timeForEspNow = (currentMillis - previousEspNowMillis >= espNowInterval);
  bool timeForFirebase = (currentMillis - previousFirebaseMillis >= firebaseInterval);

  if (pirChanged || timeForEspNow || timeForFirebase) {
    // อ่านค่าแสงล่าสุด
    int ldrRaw = analogRead(LDR_PIN);
    int ldrInverted = 4095 - ldrRaw;
    float lightPercent = (ldrInverted / 4095.0f) * 100.0f;

    // 2. ส่งข้อมูลผ่าน ESP-NOW ไปยัง Node 2 (ทุก 2 วินาที หรือทันทีเมื่อ PIR เปลี่ยน)
    if (pirChanged || timeForEspNow) {
      previousEspNowMillis = currentMillis;

      Serial.printf("PIR: %s | LDR: %d (%.1f%%) | Temp: %.2f °C | Humidity: %.2f %%\n",
                    (pirState == HIGH ? "DETECTED" : "CLEAR"),
                    ldrInverted,
                    lightPercent,
                    lastTemp,
                    lastHum);

      Node1Packet pkt;
      pkt.pir = pirState;
      pkt.ldr_percent = round(lightPercent * 10) / 10.0f;
      pkt.temp = round(lastTemp * 100) / 100.0f;
      pkt.hum = round(lastHum * 100) / 100.0f;

      esp_err_t espNowRes = esp_now_send(node2MacAddress, (uint8_t *)&pkt, sizeof(pkt));
      if (espNowRes == ESP_OK) {
        Serial.println(" -> [ESP-NOW] Sent to Node 2!");
      } else {
        Serial.printf(" -> [ESP-NOW ERROR] code=%d\n", espNowRes);
      }
    }

    // 3. ส่งข้อมูลเข้าคิว Firebase (ทุก 1 วินาที หรือทันทีเมื่อ PIR เปลี่ยน) โดยไม่บล็อก loop
    if ((pirChanged || timeForFirebase) && firebaseQueue != nullptr) {
      previousFirebaseMillis = currentMillis;

      FirebasePayload payload;
      payload.pir = pirState;
      payload.ldr_raw = ldrInverted;
      payload.ldr_percent = lightPercent;
      payload.temp = lastTemp;
      payload.hum = lastHum;

      // xQueueOverwrite จะเขียนทับค่าเก่าด้วยค่าล่าสุดเสมอ ป้องกันคิวค้าง/แรมเต็ม
      xQueueOverwrite(firebaseQueue, &payload);
    }
  }

  delay(10); // พัก CPU สั้นๆ เพื่อให้ Task อื่นและ Watchdog ทำงานได้ราบรื่น
}