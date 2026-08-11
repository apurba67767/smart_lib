#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <MFRC522.h>
#include <FastLED.h>
#include <SPI.h>

// --- Config ---
const char* WIFI_SSID = "Apurba's M17";
const char* WIFI_PASSWORD = "Netdebona";
const char* WS_HOST = "smart-lib-vvfd.onrender.com";
const uint16_t WS_PORT = 443;
const char* WS_PATH = "/?esp32=1";

// --- Hardware pins ---
#define LED_PIN 4
#define NUM_LEDS 60
#define LED_BRIGHTNESS 80
#define RFID_SS_PIN 5
#define RFID_RST_PIN 27
#define BTN_UP 12
#define BTN_DOWN 13
#define BTN_LEFT 14
#define BTN_RIGHT 15

#define DEBOUNCE_MS 50
#define HOLD_MS 2000
#define RFID_COOLDOWN_MS 2000

// --- Shelf layout ---
struct ShelfConfig {
    const char* name;
    uint8_t rows, cols, led_start;
};

const ShelfConfig SHELVES[] = {
    { "Shelf A", 3, 10, 0 },
    { "Shelf B", 3, 10, 30 },
    { "Shelf C", 3, 10, 60 },
};
const uint8_t NUM_SHELVES = 3;

// --- Globals ---
CRGB leds[NUM_LEDS];
MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);
WebSocketsClient ws;

enum State { IDLE, NAVIGATING, CONFIRMING };
State state = IDLE;
int nav_shelf = 0, nav_row = 0, nav_col = 0, nav_book_id = -1;

// --- NEW LOGIC: Solid Timer Variables ---
int timer_led = -1;
CRGB timer_color = CRGB::Black;
unsigned long timer_start_ms = 0;
unsigned long timer_duration_ms = 0;
bool timer_active = false;

unsigned long last_rfid_scan = 0;
bool ws_connected = false;

struct Button {
    uint8_t pin;
    bool last_state;
    unsigned long press_time;
    bool hold_fired;
};

Button buttons[4] = {
    { BTN_UP, HIGH, 0, false },
    { BTN_DOWN, HIGH, 0, false },
    { BTN_LEFT, HIGH, 0, false },
    { BTN_RIGHT, HIGH, 0, false },
};

// --- Forward declarations ---
void startSolidLight(int led, CRGB color, unsigned long duration);
void stopSolidLight();
void updateLEDTimer();
int navToLED(int shelf, int row, int col);
void clearAll();
void flashConfirm(int led);
void flashError(int led);
void ledToNavCoords(int led, int& shelf, int& row, int& col);

// --- WebSocket send ---
void sendJSON(JsonDocument& doc) {
    String out;
    serializeJson(doc, out);
    ws.sendTXT(out);
    Serial.println("WS: " + out);
}

// --- WebSocket event handler ---
void onWSEvent(WStype_t type, uint8_t* payload, size_t length) {
    switch (type) {
        case WStype_DISCONNECTED:
            ws_connected = false;
            Serial.printf("[WS] Disconnected\n");
            break;
        case WStype_CONNECTED:
            ws_connected = true;
            Serial.printf("[WS] Connected to %s\n", (char*)payload);
            {
                StaticJsonDocument<64> hello;
                hello["cmd"] = "handshake";
                hello["role"] = "esp32";
                String out;
                serializeJson(hello, out);
                ws.sendTXT(out);
            }
            break;
        case WStype_TEXT: {
            String raw = String((char*)payload);
            Serial.println("WS: " + raw);
            StaticJsonDocument<512> doc;
            if (deserializeJson(doc, raw) != DeserializationError::Ok) return;
            
            const char* cmd = doc["cmd"];
            if (!cmd) return;
            
            if (strcmp(cmd, "highlight_book") == 0) {
                int led = doc["led_index"];
                const char* color = doc["color"] | "green";
                // Solid light for 10 seconds (10,000ms)
                startSolidLight(led, colorFromString(color), 10000); 
                
            } else if (strcmp(cmd, "highlight_new") == 0) {
                // New registration, solid blue for 10 seconds
                startSolidLight((int)doc["led_index"], CRGB::Blue, 10000);
                
            } else if (strcmp(cmd, "start_relocation") == 0) {
                nav_book_id = doc["book_id"];
                int cur_led = doc["current_led"];
                ledToNavCoords(cur_led, nav_shelf, nav_row, nav_col);
                state = NAVIGATING;
                // Relocating takes time. Set duration to 0 (infinite) until confirmed.
                startSolidLight(cur_led, CRGB::Yellow, 0); 
                Serial.printf("[Nav] book_id=%d starting at led=%d\n", nav_book_id, cur_led);
                
            } else if (strcmp(cmd, "relocation_confirmed") == 0) {
                state = IDLE;
                flashConfirm((int)doc["led_index"]);
                
            } else if (strcmp(cmd, "slot_occupied") == 0) {
                flashError((int)doc["led_index"]);
                
            } else if (strcmp(cmd, "cancel") == 0) {
                state = IDLE;
                clearAll();
            }
            break;
        }
        default:
            break;
    }
}

// --- LED helpers ---
CRGB colorFromString(const char* s) {
    if (strcmp(s, "green") == 0) return CRGB::Green;
    if (strcmp(s, "yellow") == 0) return CRGB::Yellow;
    if (strcmp(s, "blue") == 0) return CRGB::Blue;
    if (strcmp(s, "red") == 0) return CRGB::Red;
    if (strcmp(s, "cyan") == 0) return CRGB::Cyan;
    return CRGB::White;
}

// NEW LOGIC: Turns LED on perfectly solid and starts the countdown
void startSolidLight(int led, CRGB color, unsigned long duration) {
    if (led >= 0 && led < NUM_LEDS) {
        // If another LED is already acting as a timer, turn it off first to avoid ghost lights
        if (timer_led >= 0 && timer_led != led) {
            leds[timer_led] = CRGB::Black;
        }

        timer_led = led;
        timer_color = color;
        timer_start_ms = millis();
        timer_duration_ms = duration;
        timer_active = true;
        
        // Turn it on instantly and solidly
        leds[timer_led] = timer_color;
        FastLED.show();
    }
}

// NEW LOGIC: Turns off the active timer LED
void stopSolidLight() {
    if (timer_led >= 0 && timer_led < NUM_LEDS) {
        leds[timer_led] = CRGB::Black;
        FastLED.show();
    }
    timer_led = -1;
    timer_active = false;
}

// NEW LOGIC: Monitors the 10-second countdown thousands of times a second
void updateLEDTimer() {
    if (!timer_active) return;
    
    // If duration is > 0, check if the 10 seconds have expired
    if (timer_duration_ms > 0 && (millis() - timer_start_ms >= timer_duration_ms)) {
        stopSolidLight();
    }
}

void clearAll() {
    fill_solid(leds, NUM_LEDS, CRGB::Black);
    FastLED.show();
    timer_led = -1;
    timer_active = false;
}

void flashConfirm(int led) {
    stopSolidLight();
    if (led >= 0 && led < NUM_LEDS) {
        for (int i = 0; i < 4; i++) {
            leds[led] = CRGB::Green; FastLED.show(); delay(120);
            leds[led] = CRGB::Black; FastLED.show(); delay(80);
        }
    }
}

void flashError(int led) {
    if (led >= 0 && led < NUM_LEDS) {
        for (int i = 0; i < 3; i++) {
            leds[led] = CRGB::Red; FastLED.show(); delay(100);
            leds[led] = CRGB::Black; FastLED.show(); delay(100);
        }
        // Restore navigation cursor (infinite solid)
        startSolidLight(navToLED(nav_shelf, nav_row, nav_col), CRGB::Cyan, 0); 
    }
}

// --- Coordinate helpers ---
int navToLED(int shelf, int row, int col) {
    return SHELVES[shelf].led_start + row * SHELVES[shelf].cols + col;
}

void ledToNavCoords(int led, int& shelf, int& row, int& col) {
    for (int s = 0; s < NUM_SHELVES; s++) {
        int start = SHELVES[s].led_start;
        int end = start + SHELVES[s].rows * SHELVES[s].cols - 1;
        if (led >= start && led <= end) { 
            int offset = led - start;
            shelf = s;
            row = offset / SHELVES[s].cols;
            col = offset % SHELVES[s].cols;
            return;
        }
    }
    shelf = 0; row = 0; col = 0;
}

// --- Navigation ---
void moveNav(int drow, int dcol) {
    if (state != NAVIGATING) return;
    int new_row = nav_row + drow;
    int new_col = nav_col + dcol;
    int rows = SHELVES[nav_shelf].rows;
    int cols = SHELVES[nav_shelf].cols;
    
    if (new_col < 0) { new_row--; new_col = cols - 1; }
    else if (new_col >= cols) { new_row++; new_col = 0; }
    if (new_row < 0) new_row = 0;
    if (new_row >= rows) new_row = rows - 1;
    
    nav_row = new_row;
    nav_col = new_col;
    int led = navToLED(nav_shelf, nav_row, nav_col);
    
    // UI Navigation cursor (infinite solid until confirmed)
    startSolidLight(led, CRGB::Cyan, 0); 
    Serial.printf("[Nav] shelf=%d row=%d col=%d led=%d\n", nav_shelf, nav_row, nav_col, led); 
}

void confirmNav() {
    if (state != NAVIGATING) return;
    state = CONFIRMING;
    int led = navToLED(nav_shelf, nav_row, nav_col);
    if (led >= 0 && led < NUM_LEDS) {
        for (int i = 0; i < 6; i++) {
            leds[led] = CRGB::White; FastLED.show(); delay(80);
            leds[led] = CRGB::Black; FastLED.show(); delay(60);
        }
    }
    StaticJsonDocument<128> doc;
    doc["cmd"] = "slot_selected";
    doc["book_id"] = nav_book_id;
    doc["shelf_id"] = nav_shelf + 1;
    doc["row"] = nav_row;
    doc["col"] = nav_col;
    doc["led_index"] = led;
    sendJSON(doc);
}

// --- Button handling ---
void handleButtons() {
    for (int i = 0; i < 4; i++) {
        Button& btn = buttons[i];
        bool reading = digitalRead(btn.pin);
        
        if (reading == LOW && btn.last_state == HIGH) {
            btn.press_time = millis();
            btn.hold_fired = false;
        }
        if (reading == LOW && !btn.hold_fired) {
            if (millis() - btn.press_time >= HOLD_MS) { 
                btn.hold_fired = true;
                confirmNav();
            }
        }
        if (reading == HIGH && btn.last_state == LOW) {
            if (!btn.hold_fired && (millis() - btn.press_time >= DEBOUNCE_MS)) { 
                switch (btn.pin) {
                    case BTN_UP: moveNav(-1, 0); break;
                    case BTN_DOWN: moveNav(1, 0); break;
                    case BTN_LEFT: moveNav(0, 1); break;
                    case BTN_RIGHT: moveNav(0, 1); break;
                }
            }
        }
        btn.last_state = reading;
    }
}

// --- RFID ---
void handleRFID() { 
    if (state != IDLE) return;
    if (millis() - last_rfid_scan < RFID_COOLDOWN_MS) return;
    if (!rfid.PICC_IsNewCardPresent()) return;
    if (!rfid.PICC_ReadCardSerial()) return;
    
    String uid = "";
    for (byte i = 0; i < rfid.uid.size; i++) {
        if (i > 0) uid += ":";
        uid += String(rfid.uid.uidByte[i], HEX);
    }
    uid.toUpperCase();
    Serial.println("[RFID] Scanned: " + uid);
    last_rfid_scan = millis();
    
    StaticJsonDocument<128> doc;
    doc["cmd"] = "rfid_scan";
    doc["rfid_uid"] = uid;
    sendJSON(doc);
    
    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();
}

// --- WiFi ---
void connectWiFi() {
    Serial.print("[WiFi] Connecting");
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    while (WiFi.status() != WL_CONNECTED) {
        delay(500); 
        Serial.print(".");
    }
    Serial.println("\n[WiFi] Connected: " + WiFi.localIP().toString());
}

// --- Setup ---
void setup() {
    Serial.begin(115200);
    delay(500);
    Serial.println("\n[Boot] Smart Library ESP32");
    
    pinMode(BTN_UP, INPUT_PULLUP);
    pinMode(BTN_DOWN, INPUT_PULLUP);
    pinMode(BTN_LEFT, INPUT_PULLUP);
    pinMode(BTN_RIGHT, INPUT_PULLUP);
    
    FastLED.addLeds<WS2812B, LED_PIN, GRB>(leds, NUM_LEDS);
    FastLED.setBrightness(LED_BRIGHTNESS);
    clearAll();
    SPI.begin();
    rfid.PCD_Init();
    Serial.println("[RFID] Ready");
    
    connectWiFi();
    
    ws.beginSSL(WS_HOST, WS_PORT, WS_PATH, "", "");
    ws.onEvent(onWSEvent);
    ws.setReconnectInterval(5000);
    ws.enableHeartbeat(20000, 5000, 2);
    
    Serial.println("[WS] Connecting securely to wss://" + String(WS_HOST) + String(WS_PATH));
    
    for (int i = 0; i < NUM_LEDS; i++) {
        leds[i] = CRGB::DarkBlue; FastLED.show(); delay(12);
        leds[i] = CRGB::Black; FastLED.show();
    }
    Serial.println("[Boot] Ready");
}

// --- Loop ---
void loop() {
    ws.loop();
    handleRFID();
    handleButtons();
    updateLEDTimer(); // Now correctly monitors the solid light for exactly 10s!
}