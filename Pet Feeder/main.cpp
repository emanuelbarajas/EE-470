
#include <Arduino.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <ArduinoJson.h>
#include <HX711.h>
#include <time.h>
#include <math.h>

#include "secrets.h"

// ==================================================
// EE 470 - Smart Pet Feeding Monitor
// Version 8.4
// HX711 + IR + TARE + REFILL + OLED + RED LED
// Wi-Fi + HTTPS + Hostinger MariaDB
// ==================================================

// --------------------------------------------------
// Pin Configuration
// --------------------------------------------------

#define HX711_DOUT D5
#define HX711_SCK  D6
#define IR_PIN     D7

#define TARE_PIN   D2
#define REFILL_PIN D1

#define OLED_SDA   D3
#define OLED_SCL   D4

#define RED_LED_PIN D0

// --------------------------------------------------
// OLED Configuration
// --------------------------------------------------

// Set to 1 if your display uses SH1106
// Set to 0 if your display uses SSD1306
#define OLED_SH1106 0

#if OLED_SH1106
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(
    U8G2_R0, U8X8_PIN_NONE
);
#else
U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(
    U8G2_R0, U8X8_PIN_NONE
);
#endif

// --------------------------------------------------
// Scale Configuration
// --------------------------------------------------

const float CALIBRATION_FACTOR = 214.16f;

const int WEIGHT_WINDOW = 10;

const float MIN_CONSUMPTION_G = 2.0f;

const float STABILITY_TOLERANCE_G = 1.0f;

const int STABLE_READINGS_REQUIRED = 5;

// --------------------------------------------------
// IR Configuration
// --------------------------------------------------

const unsigned long IR_SAMPLE_INTERVAL = 50;
const unsigned long ABSENCE_TIMEOUT = 2000;

const int IR_WINDOW_SIZE = 20;
const int IR_DETECTION_THRESHOLD = 3;

// --------------------------------------------------
// Food Warning Configuration
// --------------------------------------------------

// LED turns ON at or below this weight
const float EMPTY_THRESHOLD_G = 10.0f;

// LED turns OFF at or above this weight
const float FOOD_AVAILABLE_G = 12.0f;

// Food bar maximum for OLED
const float FOOD_BAR_MAX_G = 300.0f;

// LED is active HIGH with D0 -> resistor -> LED -> GND
const uint8_t LED_ON = HIGH;
const uint8_t LED_OFF = LOW;

// --------------------------------------------------
// Timing Configuration
// --------------------------------------------------

const unsigned long BUTTON_DEBOUNCE_MS = 50;

const unsigned long STATUS_INTERVAL = 1000;

const unsigned long WIFI_RETRY_MS = 10000;

const unsigned long HTTP_RETRY_MS = 10000;

const unsigned long STABLE_TIMEOUT_MS = 10000;

const unsigned long OLED_INTERVAL = 250;

const unsigned long EVENT_DISPLAY_MS = 4000;

// --------------------------------------------------
// HX711 Variables
// --------------------------------------------------

HX711 scale;

bool scaleReady = false;

float weightSamples[WEIGHT_WINDOW] = {0};

int weightIndex = 0;
int weightCount = 0;

float weightSum = 0;

float currentWeight = NAN;
float previousWeight = NAN;
float lastStableWeight = NAN;

int stableReadings = 0;
bool weightStable = false;

// --------------------------------------------------
// IR Variables
// --------------------------------------------------

bool irSamples[IR_WINDOW_SIZE] = {false};

int irIndex = 0;
int irCount = 0;
int irDetectionCount = 0;

bool rawPresence = false;
bool filteredPresence = false;

unsigned long lastIRSample = 0;
unsigned long lastPositiveDetection = 0;

// --------------------------------------------------
// Feeding Session State
// --------------------------------------------------

enum FeedingState {
    IDLE,
    FEEDING,
    WAITING_FOR_STABLE_WEIGHT
};

FeedingState feedingState = IDLE;

unsigned long sessionStartTime = 0;
unsigned long sessionEndTime = 0;

float startingWeight = 0;
float endingWeight = 0;

// --------------------------------------------------
// Button State
// --------------------------------------------------

struct ButtonState {
    uint8_t pin;
    bool lastReading;
    bool stableState;
    unsigned long lastChange;
};

ButtonState tareButton = {
    TARE_PIN, HIGH, HIGH, 0
};

ButtonState refillButton = {
    REFILL_PIN, HIGH, HIGH, 0
};

// --------------------------------------------------
// Event Queue
// --------------------------------------------------

struct FeedingEvent {
    int duration;
    float grams;
    int code;
    String token;
};

const int QUEUE_SIZE = 10;

FeedingEvent eventQueue[QUEUE_SIZE];

int queueHead = 0;
int queueTail = 0;
int queueCount = 0;

unsigned long lastHTTPAttempt = 0;
unsigned long lastWiFiAttempt = 0;
unsigned long lastStatusPrint = 0;

bool httpAttempted = false;

// --------------------------------------------------
// OLED State
// --------------------------------------------------

enum DisplayEvent {
    DISPLAY_NONE,
    DISPLAY_REFILL,
    DISPLAY_ATE,
    DISPLAY_TARE,
    DISPLAY_NO_EATING
};

DisplayEvent displayEvent = DISPLAY_NONE;

float displayEventGrams = 0;

unsigned long displayEventStart = 0;
unsigned long lastOLEDUpdate = 0;

// --------------------------------------------------
// Food Status
// --------------------------------------------------

bool foodEmpty = true;
bool foodStatusInitialized = false;

// ==================================================
// WEIGHT SENSOR
// ==================================================

// --------------------------------------------------
// Reset Weight Filter
// --------------------------------------------------

void resetWeightFilter() {

    weightIndex = 0;
    weightCount = 0;
    weightSum = 0;

    for (int i = 0; i < WEIGHT_WINDOW; i++) {
        weightSamples[i] = 0.0f;
    }

    currentWeight = NAN;
    previousWeight = NAN;
    lastStableWeight = NAN;

    stableReadings = 0;
    weightStable = false;

    foodStatusInitialized = false;

    // Avoid displaying an incorrect food state
    // until the first valid weight measurement.
    digitalWrite(RED_LED_PIN, LED_OFF);
}

// --------------------------------------------------
// Initialize Scale
// --------------------------------------------------

void initializeScale() {

    Serial.println("[HX711] Initializing...");

    scale.begin(HX711_DOUT, HX711_SCK);

    unsigned long start = millis();

    while (!scale.is_ready()) {

        if (millis() - start >= 5000) {

            Serial.println(
                "[ERROR] HX711 not responding."
            );

            return;
        }

        delay(100);
    }

    scaleReady = true;

    scale.set_scale(CALIBRATION_FACTOR);

    Serial.println(
        "[HX711] Keep empty bowl stationary."
    );

    delay(2000);

    scale.tare(20);

    resetWeightFilter();

    Serial.println("[HX711] Tare complete.");
}

// --------------------------------------------------
// Non-blocking Weight Acquisition
// --------------------------------------------------

void updateWeight() {

    if (!scaleReady || !scale.is_ready()) {
        return;
    }

    // Read one HX711 sample
    long raw = scale.read();

    float weight =
        (raw - scale.get_offset()) /
        CALIBRATION_FACTOR;

    // Normalize near-zero values
    if (fabs(weight) < 0.5f) {
        weight = 0.0f;
    }

    // Remove oldest sample
    if (weightCount == WEIGHT_WINDOW) {

        weightSum -= weightSamples[weightIndex];

    } else {

        weightCount++;
    }

    // Store newest sample
    weightSamples[weightIndex] = weight;

    weightSum += weight;

    weightIndex =
        (weightIndex + 1) % WEIGHT_WINDOW;

    // Calculate average
    currentWeight = weightSum / weightCount;

    if (fabs(currentWeight) < 0.5f) {
        currentWeight = 0.0f;
    }

    // Check stability
    if (!isnan(previousWeight)) {

        if (
            fabs(currentWeight - previousWeight)
            <= STABILITY_TOLERANCE_G
        ) {

            stableReadings++;

        } else {

            stableReadings = 0;
        }
    }

    previousWeight = currentWeight;

    weightStable =
        stableReadings >= STABLE_READINGS_REQUIRED;

    // Preserve stable pre-session weight
    if (
        weightStable &&
        feedingState == IDLE &&
        !filteredPresence
    ) {

        lastStableWeight = currentWeight;
    }
}

// ==================================================
// IR SENSOR
// ==================================================

void updateIR() {

    unsigned long now = millis();

    if (
        now - lastIRSample <
        IR_SAMPLE_INTERVAL
    ) {
        return;
    }

    lastIRSample = now;

    // Active LOW
    rawPresence =
        digitalRead(IR_PIN) == LOW;

    // Remove oldest sample
    if (irCount == IR_WINDOW_SIZE) {

        if (irSamples[irIndex]) {
            irDetectionCount--;
        }

    } else {

        irCount++;
    }

    // Store newest sample
    irSamples[irIndex] = rawPresence;

    if (rawPresence) {

        irDetectionCount++;
        lastPositiveDetection = now;
    }

    irIndex =
        (irIndex + 1) % IR_WINDOW_SIZE;

    // Enter detected state
    if (!filteredPresence) {

        if (
            irCount == IR_WINDOW_SIZE &&
            irDetectionCount >=
            IR_DETECTION_THRESHOLD
        ) {

            filteredPresence = true;

            Serial.println(
                "[IR] PRESENCE DETECTED"
            );
        }
    }

    // Exit detected state
    else if (
        now - lastPositiveDetection >=
        ABSENCE_TIMEOUT
    ) {

        filteredPresence = false;

        Serial.println(
            "[IR] PRESENCE ENDED"
        );
    }
}

// ==================================================
// BUTTONS
// ==================================================

// --------------------------------------------------
// Debounce Button
// --------------------------------------------------

bool buttonPressed(ButtonState &button) {

    bool reading = digitalRead(button.pin);

    if (reading != button.lastReading) {
        button.lastChange = millis();
    }

    if (
        millis() - button.lastChange >=
        BUTTON_DEBOUNCE_MS
    ) {

        if (reading != button.stableState) {

            button.stableState = reading;

            if (button.stableState == LOW) {

                button.lastReading = reading;

                return true;
            }
        }
    }

    button.lastReading = reading;

    return false;
}

// --------------------------------------------------
// OLED Event Notification
// --------------------------------------------------

void showEvent(
    DisplayEvent event,
    float grams = 0
) {

    displayEvent = event;
    displayEventGrams = grams;
    displayEventStart = millis();
}

// --------------------------------------------------
// TARE Button
// --------------------------------------------------

void handleTare() {

    if (
        !scaleReady ||
        feedingState != IDLE ||
        filteredPresence
    ) {

        Serial.println("[TARE] Rejected.");
        return;
    }

    Serial.println("[TARE] Taring...");

    if (!scale.wait_ready_timeout(3000)) {

        Serial.println(
            "[TARE] HX711 timeout."
        );

        return;
    }

    scale.tare(10);

    resetWeightFilter();

    showEvent(DISPLAY_TARE);

    Serial.println("[TARE] Complete.");
}

// ==================================================
// EVENT QUEUE
// ==================================================

// --------------------------------------------------
// Generate Unique Event Token
// --------------------------------------------------

String createEventToken() {

    char token[33];

    for (int i = 0; i < 4; i++) {

        uint32_t value = ESP.random();

        snprintf(
            token + i * 8,
            9,
            "%08x",
            (unsigned int)value
        );
    }

    token[32] = '\0';

    return String(token);
}

// --------------------------------------------------
// Queue Event
// --------------------------------------------------

bool queueEvent(
    int duration,
    float grams,
    int code
) {

    if (queueCount >= QUEUE_SIZE) {

        Serial.println("[QUEUE] Full!");

        return false;
    }

    FeedingEvent &event =
        eventQueue[queueTail];

    event.duration = duration;

    event.grams =
        roundf(grams * 100.0f) / 100.0f;

    event.code = code;

    event.token = createEventToken();

    queueTail =
        (queueTail + 1) % QUEUE_SIZE;

    queueCount++;

    Serial.print("[QUEUE] Pending: ");
    Serial.println(queueCount);

    return true;
}

// --------------------------------------------------
// REFILL Button
// --------------------------------------------------

void handleRefill() {

    if (
        !scaleReady ||
        feedingState != IDLE ||
        filteredPresence
    ) {

        Serial.println(
            "[REFILL] Rejected during feeding."
        );

        return;
    }

    if (
        !weightStable ||
        isnan(currentWeight)
    ) {

        Serial.println(
            "[REFILL] Weight not stable."
        );

        return;
    }

    float refillWeight = currentWeight;

    if (refillWeight < 0) {
        refillWeight = 0;
    }

    if (refillWeight > 5000) {

        Serial.println(
            "[REFILL] Weight out of range."
        );

        return;
    }

    if (
        queueEvent(
            -1,
            refillWeight,
            -1
        )
    ) {

        showEvent(
            DISPLAY_REFILL,
            refillWeight
        );

        Serial.print("[REFILL] ");
        Serial.print(refillWeight, 2);
        Serial.println(" g queued.");
    }
}

// --------------------------------------------------
// Check Buttons
// --------------------------------------------------

void checkButtons() {

    if (buttonPressed(tareButton)) {
        handleTare();
    }

    if (buttonPressed(refillButton)) {
        handleRefill();
    }
}

// ==================================================
// FEEDING SESSION
// ==================================================

// --------------------------------------------------
// Start Session
// --------------------------------------------------

void startSession() {

    if (isnan(lastStableWeight)) {
        return;
    }

    startingWeight = lastStableWeight;

    sessionStartTime = millis();

    feedingState = FEEDING;

    Serial.print("[SESSION] Started at ");
    Serial.print(startingWeight, 2);
    Serial.println(" g");
}

// --------------------------------------------------
// End Session
// --------------------------------------------------

void endSession() {

    sessionEndTime = millis();

    feedingState =
        WAITING_FOR_STABLE_WEIGHT;

    stableReadings = 0;
    weightStable = false;

    Serial.println(
        "[SESSION] Waiting for stable weight..."
    );
}

// --------------------------------------------------
// Finalize Session
// --------------------------------------------------

void finalizeSession() {

    endingWeight = currentWeight;

    float consumed =
        startingWeight - endingWeight;

    if (fabs(consumed) < 0.5f) {
        consumed = 0.0f;
    }

    unsigned long duration =
        (sessionEndTime - sessionStartTime) / 1000;

    if (consumed >= MIN_CONSUMPTION_G) {

        showEvent(
            DISPLAY_ATE,
            consumed
        );

        Serial.print("[ATE] ");
        Serial.print(consumed, 2);
        Serial.println(" g");

        queueEvent(
            (int)max(1UL, duration),
            consumed,
            1
        );

    } else {

        showEvent(DISPLAY_NO_EATING);

        Serial.println(
            "[EVENT] NO EATING"
        );
    }

    feedingState = IDLE;
}

// --------------------------------------------------
// Feeding State Machine
// --------------------------------------------------

void detectSession() {

    switch (feedingState) {

        case IDLE:

            if (
                filteredPresence &&
                !isnan(lastStableWeight)
            ) {

                startSession();
            }

            break;

        case FEEDING:

            if (!filteredPresence) {

                endSession();
            }

            break;

        case WAITING_FOR_STABLE_WEIGHT:

            if (filteredPresence) {

                feedingState = FEEDING;

            } else if (
                weightStable &&
                !isnan(currentWeight)
            ) {

                finalizeSession();

            } else if (
                millis() - sessionEndTime >
                STABLE_TIMEOUT_MS
            ) {

                Serial.println(
                    "[SESSION] Weight timeout."
                );

                feedingState = IDLE;
            }

            break;
    }
}

// ==================================================
// FOOD STATUS + RED LED
// ==================================================

// --------------------------------------------------
// Update Empty-Food Status
// --------------------------------------------------

void updateFoodStatus() {

    // Do not change the LED when the scale
    // does not have a valid measurement.
    if (isnan(currentWeight)) {
        return;
    }

    // Initialize state from first valid weight
    if (!foodStatusInitialized) {

        foodEmpty =
            currentWeight <= EMPTY_THRESHOLD_G;

        foodStatusInitialized = true;
    }

    // Hysteresis: empty -> food available
    else if (
        foodEmpty &&
        currentWeight >= FOOD_AVAILABLE_G
    ) {

        foodEmpty = false;

        Serial.println(
            "[FOOD] Food available."
        );
    }

    // Hysteresis: available -> empty
    else if (
        !foodEmpty &&
        currentWeight <= EMPTY_THRESHOLD_G
    ) {

        foodEmpty = true;

        Serial.println(
            "[FOOD] NO FOOD!"
        );
    }

    // LED follows the food state
    digitalWrite(
        RED_LED_PIN,
        foodEmpty ? LED_ON : LED_OFF
    );
}

// ==================================================
// OLED DISPLAY
// ==================================================

// --------------------------------------------------
// Header
// --------------------------------------------------

void drawHeader() {

    oled.setFont(u8g2_font_6x10_tf);

    oled.drawStr(
        0, 9,
        "PET FEEDER"
    );

    if (
        WiFi.status() ==
        WL_CONNECTED
    ) {

        oled.drawStr(
            95, 9,
            "WiFi"
        );

    } else {

        oled.drawStr(
            95, 9,
            "OFF"
        );
    }

    oled.drawHLine(
        0, 12, 128
    );
}

// --------------------------------------------------
// Center Text
// --------------------------------------------------

void drawCentered(
    const char *text,
    int y
) {

    int width =
        oled.getStrWidth(text);

    oled.drawStr(
        (128 - width) / 2,
        y,
        text
    );
}

// --------------------------------------------------
// Main Dashboard
// --------------------------------------------------

void drawDashboard() {

    drawHeader();

    oled.setFont(
        u8g2_font_5x7_tf
    );

    oled.drawStr(
        0, 23,
        "FOOD WEIGHT"
    );

    char weightText[20];

    if (isnan(currentWeight)) {

        strcpy(
            weightText,
            "--.- g"
        );

    } else {

        snprintf(
            weightText,
            sizeof(weightText),
            "%.1f g",
            max(0.0f, currentWeight)
        );
    }

    oled.setFont(
        u8g2_font_logisoso20_tf
    );

    oled.drawStr(
        0, 48,
        weightText
    );

    oled.setFont(
        u8g2_font_5x7_tf
    );

    if (
        feedingState ==
        FEEDING
    ) {

        oled.drawStr(
            0, 57,
            "FEEDING..."
        );

    } else {

        oled.drawStr(
            0, 57,
            "READY"
        );
    }

    // Food level bar
    oled.drawFrame(
        70, 53,
        58, 9
    );

    float grams =
        isnan(currentWeight)
        ? 0
        : max(0.0f, currentWeight);

    int barWidth =
        (int)(
            min(
                grams,
                FOOD_BAR_MAX_G
            ) /
            FOOD_BAR_MAX_G *
            54.0f
        );

    oled.drawBox(
        72, 55,
        barWidth, 5
    );
}

// --------------------------------------------------
// Notification Screen
// --------------------------------------------------

void drawNotification(
    const char *title,
    const char *subtitle
) {

    drawHeader();

    oled.setFont(
        u8g2_font_6x10_tf
    );

    drawCentered(
        title, 29
    );

    oled.setFont(
        u8g2_font_logisoso16_tf
    );

    drawCentered(
        subtitle, 53
    );
}

// --------------------------------------------------
// Update OLED
// --------------------------------------------------

void updateOLED() {

    unsigned long now = millis();

    if (
        now - lastOLEDUpdate <
        OLED_INTERVAL
    ) {
        return;
    }

    lastOLEDUpdate = now;

    if (
        displayEvent != DISPLAY_NONE &&
        now - displayEventStart >=
        EVENT_DISPLAY_MS
    ) {

        displayEvent = DISPLAY_NONE;
    }

    oled.clearBuffer();

    char value[24];

    if (
        displayEvent != DISPLAY_NONE
    ) {

        switch (displayEvent) {

            case DISPLAY_REFILL:

                snprintf(
                    value,
                    sizeof(value),
                    "%.1f g",
                    displayEventGrams
                );

                drawNotification(
                    "REFILL",
                    value
                );

                break;

            case DISPLAY_ATE:

                snprintf(
                    value,
                    sizeof(value),
                    "%.1f g",
                    displayEventGrams
                );

                drawNotification(
                    "ATE",
                    value
                );

                break;

            case DISPLAY_TARE:

                drawNotification(
                    "TARE",
                    "0.0 g"
                );

                break;

            case DISPLAY_NO_EATING:

                drawNotification(
                    "NO EATING",
                    "0.0 g"
                );

                break;

            default:
                break;
        }

    } else if (
        foodStatusInitialized &&
        foodEmpty
    ) {

        drawNotification(
            "NO FOOD",
            "REFILL"
        );

    } else {

        drawDashboard();
    }

    oled.sendBuffer();
}

// ==================================================
// WIFI + HTTPS
// ==================================================

// --------------------------------------------------
// Wi-Fi Connection
// --------------------------------------------------

void checkWiFi() {

    if (
        WiFi.status() ==
        WL_CONNECTED
    ) {
        return;
    }

    unsigned long now = millis();

    if (
        now - lastWiFiAttempt <
        WIFI_RETRY_MS
    ) {
        return;
    }

    lastWiFiAttempt = now;

    WiFi.begin(
        WIFI_SSID,
        WIFI_PASSWORD
    );
}

// --------------------------------------------------
// HTTPS Transmission
// --------------------------------------------------

bool sendEvent(
    const FeedingEvent &event
) {

    if (
        WiFi.status() !=
        WL_CONNECTED
    ) {
        return false;
    }

    BearSSL::WiFiClientSecure client;

    BearSSL::X509List trustAnchor(
        FEEDING_ROOT_CA_PEM
    );

    client.setTrustAnchors(
        &trustAnchor
    );

    client.setTimeout(5000);

    HTTPClient http;

    if (
        !http.begin(
            client,
            FEEDING_API_URL
        )
    ) {

        return false;
    }

    http.setTimeout(5000);

    http.addHeader(
        "Content-Type",
        "application/json"
    );

    http.addHeader(
        "X-API-Key",
        FEEDING_API_KEY
    );

    JsonDocument doc;

    doc["duration_s"] =
        event.duration;

    doc["ATE_g"] =
        event.grams;

    doc["code"] =
        event.code;

    doc["event_token"] =
        event.token;

    String payload;

    serializeJson(
        doc,
        payload
    );

    Serial.println(
        "[HTTPS] Sending event..."
    );

    int status =
        http.POST(payload);

    String response =
        http.getString();

    Serial.print(
        "[HTTPS] Status: "
    );

    Serial.println(status);

    if (status < 0) {

        Serial.println(
            http.errorToString(status)
        );
    }

    http.end();

    if (
        status != 200 &&
        status != 201
    ) {

        return false;
    }

    JsonDocument result;

    if (
        deserializeJson(
            result,
            response
        )
    ) {

        return false;
    }

    return strcmp(
        result["status"] | "",
        "success"
    ) == 0;
}

// --------------------------------------------------
// Process Event Queue
// --------------------------------------------------

void processQueue() {

    if (
        queueCount == 0 ||
        feedingState != IDLE ||
        filteredPresence ||
        WiFi.status() != WL_CONNECTED ||
        time(nullptr) < 1700000000
    ) {
        return;
    }

    unsigned long now = millis();

    if (
        httpAttempted &&
        now - lastHTTPAttempt <
        HTTP_RETRY_MS
    ) {
        return;
    }

    httpAttempted = true;
    lastHTTPAttempt = now;

    if (
        sendEvent(
            eventQueue[queueHead]
        )
    ) {

        eventQueue[queueHead].token = "";

        queueHead =
            (queueHead + 1) % QUEUE_SIZE;

        queueCount--;

        Serial.println(
            "[DATABASE] Event stored."
        );
    }
}

// ==================================================
// SERIAL STATUS
// ==================================================

void printStatus() {

    if (
        millis() - lastStatusPrint <
        STATUS_INTERVAL
    ) {
        return;
    }

    lastStatusPrint = millis();

    Serial.print(
        "[PRESENCE] "
    );

    Serial.print(
        filteredPresence ? 1 : 0
    );

    Serial.print(
        " | [WEIGHT] "
    );

    if (!isnan(currentWeight)) {

        Serial.print(
            currentWeight, 2
        );

    } else {

        Serial.print(
            "Unavailable"
        );
    }

    Serial.print(
        " g | [FOOD] "
    );

    if (!foodStatusInitialized) {

        Serial.print(
            "UNKNOWN"
        );

    } else {

        Serial.print(
            foodEmpty ? "EMPTY" : "AVAILABLE"
        );
    }

    Serial.print(
        " | [LED] "
    );

    Serial.print(
        foodStatusInitialized && foodEmpty
        ? "ON"
        : "OFF"
    );

    Serial.print(
        " | [QUEUE] "
    );

    Serial.print(
        queueCount
    );

    Serial.print(
        " | [WIFI] "
    );

    Serial.println(
        WiFi.status() ==
        WL_CONNECTED
        ? "CONNECTED"
        : "DISCONNECTED"
    );
}

// ==================================================
// SETUP
// ==================================================

void setup() {

    Serial.begin(115200);
    delay(1000);

    // Configure pins
    pinMode(
        IR_PIN,
        INPUT_PULLUP
    );

    pinMode(
        TARE_PIN,
        INPUT_PULLUP
    );

    pinMode(
        REFILL_PIN,
        INPUT_PULLUP
    );

    pinMode(
        RED_LED_PIN,
        OUTPUT
    );

    // LED OFF until weight is valid
    digitalWrite(
        RED_LED_PIN,
        LED_OFF
    );

    // Initialize OLED
    Wire.begin(
        OLED_SDA,
        OLED_SCL
    );

    oled.setI2CAddress(
        0x3C * 2
    );

    oled.begin();

    oled.clearBuffer();

    oled.setFont(
        u8g2_font_6x10_tf
    );

    oled.drawStr(
        12, 30,
        "SMART PET FEEDER"
    );

    oled.drawStr(
        22, 45,
        "INITIALIZING..."
    );

    oled.sendBuffer();

    // Initialize scale
    initializeScale();

    // Initialize button states
    tareButton.lastReading =
        digitalRead(TARE_PIN);

    tareButton.stableState =
        tareButton.lastReading;

    refillButton.lastReading =
        digitalRead(REFILL_PIN);

    refillButton.stableState =
        refillButton.lastReading;

    // Initialize Wi-Fi
    WiFi.mode(WIFI_STA);

    WiFi.setAutoReconnect(true);

    WiFi.persistent(false);

    // NTP for HTTPS certificate validation
    configTime(
        0,
        0,
        "pool.ntp.org",
        "time.google.com"
    );

    lastWiFiAttempt =
        millis() - WIFI_RETRY_MS;

    Serial.println();
    Serial.println(
        "================================"
    );

    Serial.println(
        "EE 470 - Smart Pet Feeding"
    );

    Serial.println(
        "Version 8.4"
    );

    Serial.println(
        "OLED + RED LED + Hostinger"
    );

    Serial.println(
        "================================"
    );

    Serial.println(
        "[SYSTEM] Monitoring started."
    );
}

// ==================================================
// MAIN LOOP
// ==================================================

void loop() {

    // Read sensors
    updateIR();
    updateWeight();

    // Handle user controls
    checkButtons();

    // Detect feeding activity
    detectSession();

    // Update food-empty status
    updateFoodStatus();

    // Maintain Wi-Fi and database queue
    checkWiFi();
    processQueue();

    // Update display and serial output
    updateOLED();
    printStatus();

    yield();
}
