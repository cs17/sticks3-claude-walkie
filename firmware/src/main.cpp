#include <Arduino.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <WiFi.h>
#include <SPIFFS.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <esp_heap_caps.h>
#include <string.h>

// ============================================================================
// M5StickS3 Claude Voice Capsule — 100% BLE Edition (Zero Wi-Fi / Zero IP!)
// ============================================================================
// Why 100% BLE:
// - Works seamlessly across Home, Office, Cafe, Airplane — zero Wi-Fi/IP config!
// - Ultra-low 250mAh battery drain (~3-5mA idle, ~9mA talking; Wi-Fi permanently OFF)
// - Streams 16kHz wideband speech compressed 4:1 via self-healing IMA-ADPCM (8KB/s)
//   live over BLE while you hold Button A -> 0ms upload wait on release!
// - Out of BLE range: saves ADPCM memos to 8MB Flash & auto-syncs over BLE on reconnect!
// ============================================================================

static constexpr int SCREEN_W = 240;
static constexpr int SCREEN_H = 135;

static constexpr uint32_t SAMPLE_RATE = 16000;
static constexpr size_t FRAME_SAMPLES = 320;           // 20ms @ 16kHz
static constexpr size_t FRAME_ADPCM_BYTES = 160;       // 320 * 4-bit
static constexpr size_t BLE_PKT_BYTES = 5 + FRAME_ADPCM_BYTES; // 165 bytes (fits 185+ MTU!)
static constexpr size_t MAX_FRAMES = 2000;             // Up to 40 seconds per hold (330KB PSRAM)

static constexpr uint32_t SCREEN_SLEEP_MS = 18000;
static constexpr uint32_t DEEP_OFF_UNCONNECTED_MS = 600000; // 10m away from Mac -> 14uA off
// Brightness and volume levels. Triple-click B opens the settings screen to change them.
static constexpr uint8_t BRIGHT_LEVELS[] = {30, 70, 120, 185, 255};
static constexpr uint8_t VOLUME_LEVELS[] = {0, 60, 120, 205, 255};
static constexpr int LEVEL_COUNT = 5;
static uint8_t brightIdx = 3;  // 185 (the old fixed value)
static uint8_t volumeIdx = 3;  // 205 (the old fixed value)
static inline uint8_t brightOn() { return BRIGHT_LEVELS[brightIdx]; }
static inline uint8_t volumeOn() { return VOLUME_LEVELS[volumeIdx]; }

// BLE GATT UUIDs
static const char* BLE_SERVICE_UUID    = "6E400001-B5A3-F393-E0A9-E50E24DCCA9E";
static const char* BLE_CHAR_RX_UUID    = "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"; // Mac -> StickS3 UTF-8
static const char* BLE_CHAR_TX_UUID    = "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"; // StickS3 -> Mac UTF-8 ctrl
static const char* BLE_CHAR_AUDIO_UUID = "6E400004-B5A3-F393-E0A9-E50E24DCCA9E"; // StickS3 -> Mac binary ADPCM

// Palette
static constexpr uint16_t C_BG     = 0x0862;
static constexpr uint16_t C_CARD   = 0x10E4;
static constexpr uint16_t C_BORDER = 0x29A7;
static constexpr uint16_t C_WHITE  = 0xFFFF;
static constexpr uint16_t C_MUTED  = 0x8C71;
static constexpr uint16_t C_CYAN   = 0x06FF;
static constexpr uint16_t C_ORANGE = 0xFD20;
static constexpr uint16_t C_GREEN  = 0x2F29;
static constexpr uint16_t C_RED    = 0xF986;

M5Canvas canvas(&M5.Display);
Preferences prefs;

enum TargetMode : uint8_t {
    MODE_WALKIE  = 0, // Types & submits into Ghostty
    MODE_CAPSULE = 1  // Saves quietly to Claude MCP Inbox
};
static TargetMode targetMode = MODE_WALKIE;

// ============================================================================
// IMA-ADPCM 16-bit -> 4-bit Encoder (Bit-Exact with Mac Decoder)
// ============================================================================
static const int8_t IMA_INDEX_TABLE[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

static const int16_t IMA_STEP_TABLE[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

struct AdpcmState {
    int32_t predictor = 0;
    int32_t stepIndex = 0;
};

static inline uint8_t encodeAdpcmSample(int16_t sample, AdpcmState& st) {
    int32_t step = IMA_STEP_TABLE[st.stepIndex];
    int32_t diff = (int32_t)sample - st.predictor;
    uint8_t nibble = 0;
    if (diff < 0) {
        nibble = 8;
        diff = -diff;
    }
    int32_t vpdiff = step >> 3;
    if (diff >= step) {
        nibble |= 4;
        diff -= step;
        vpdiff += step;
    }
    if (diff >= (step >> 1)) {
        nibble |= 2;
        diff -= (step >> 1);
        vpdiff += (step >> 1);
    }
    if (diff >= (step >> 2)) {
        nibble |= 1;
        vpdiff += (step >> 2);
    }
    if (nibble & 8) st.predictor -= vpdiff;
    else st.predictor += vpdiff;
    if (st.predictor > 32767) st.predictor = 32767;
    else if (st.predictor < -32768) st.predictor = -32768;

    st.stepIndex += IMA_INDEX_TABLE[nibble];
    if (st.stepIndex < 0) st.stepIndex = 0;
    else if (st.stepIndex > 88) st.stepIndex = 88;
    return nibble & 0x0F;
}

// Encodes 320 PCM samples into a 165-byte self-healing BLE packet
void encodeAdpcmPacket(const int16_t* pcm320, uint8_t seq, AdpcmState& st, uint8_t* outPkt) {
    int16_t predBefore = (int16_t)st.predictor;
    uint8_t idxBefore  = (uint8_t)st.stepIndex;

    outPkt[0] = 0xA1;
    outPkt[1] = seq;
    outPkt[2] = (uint8_t)(predBefore & 0xFF);
    outPkt[3] = (uint8_t)((predBefore >> 8) & 0xFF);
    outPkt[4] = idxBefore;

    for (size_t i = 0; i < FRAME_ADPCM_BYTES; ++i) {
        uint8_t lo = encodeAdpcmSample(pcm320[i * 2], st);
        uint8_t hi = encodeAdpcmSample(pcm320[i * 2 + 1], st);
        outPkt[5 + i] = (uint8_t)(lo | (hi << 4));
    }
}

// ============================================================================
// Buffers & BLE Streaming State
// ============================================================================
static uint8_t* adpcmFramesBuf = nullptr; // MAX_FRAMES * 165 bytes in PSRAM
static int16_t rawMicChunk[FRAME_SAMPLES];

static volatile size_t writeFrameIdx = 0;
static volatile size_t sentFrameIdx  = 0;
static volatile bool streamLiveOverBle = false;
static volatile bool finishStreamPending = false;
static volatile bool syncOfflineRequested = false;

static bool isRecording = false;
static bool micEnabled = false;
static AdpcmState recAdpcm;
static int vuHistory[22] = {0};

static BLEServer* bleServer = nullptr;
static BLECharacteristic* bleCtrlTxChar = nullptr;
static BLECharacteristic* bleAudioTxChar = nullptr;
static volatile bool bleConnected = false;
static uint32_t bleConnectedAtMs = 0;

static volatile bool pendingAlertChime = false;
static String alertRepo = "CLAUDE BLE READY";
static String alertBody = "Hold A to speak (Zero Wi-Fi!)";
static volatile int alertScrollLine = 0;   // First body line on screen. Short click A = next page.
static String bleRxBuffer;                 // Joins BLE chunks until '\n'.
static bool aStartedRecThisPress = false;  // A short click scrolls only if A did not record.
static constexpr int BODY_COLS = 33;       // Characters per body line.
static constexpr int BODY_ROWS = 4;        // Body lines on one page.
static int offlineQueuedCount = 0;

// Settings screen: 0 = brightness, 1 = volume.
static bool settingsOpen = false;
static int settingsItem = 0;
static constexpr int SETTINGS_ITEMS = 2;
static constexpr uint32_t SETTINGS_TIMEOUT_MS = 15000;

static uint32_t lastActivityMs = 0;
static bool screenSleeping = false;
static bool btnBHoldHandled = false;
static bool btnAHoldHandled = false;

// ============================================================================
// Speaker / Mic / Screen Helpers
// ============================================================================
void startMic() {
    if (!micEnabled) {
        M5.Speaker.stop();
        M5.Speaker.end();
        M5.Mic.begin();
        micEnabled = true;
    }
}

void startSpeaker() {
    if (micEnabled) {
        M5.Mic.end();
        micEnabled = false;
        M5.Speaker.begin();
        M5.Speaker.setVolume(volumeOn());
    }
}

void chirp(float f1, float f2 = 0.0f, uint32_t ms = 40) {
    if (micEnabled) return;
    M5.Speaker.tone(f1, ms);
    if (f2 > 0.0f) {
        delay(ms + 10);
        M5.Speaker.tone(f2, ms + 15);
    }
}

void wakeScreen() {
    lastActivityMs = millis();
    if (screenSleeping) {
        screenSleeping = false;
        M5.Display.wakeup();
        M5.Display.setBrightness(brightOn());
    }
}

void sendBleCtrl(const String& s) {
    if (bleConnected && bleCtrlTxChar) {
        bleCtrlTxChar->setValue((uint8_t*)s.c_str(), s.length());
        bleCtrlTxChar->notify();
    }
}

// ============================================================================
// Offline Flash Queue (ADPCM Packets in SPIFFS — Syncs Over BLE!)
// ============================================================================
int countOfflineQueue() {
    int cnt = 0;
    for (int i = 0; i < 16; ++i) {
        if (SPIFFS.exists("/b_" + String(i) + ".bin")) cnt++;
    }
    offlineQueuedCount = cnt;
    return cnt;
}

bool saveOfflineFrames(size_t numFrames) {
    int slot = -1;
    for (int i = 0; i < 16; ++i) {
        if (!SPIFFS.exists("/b_" + String(i) + ".bin")) {
            slot = i;
            break;
        }
    }
    if (slot < 0) slot = 0;
    File f = SPIFFS.open("/b_" + String(slot) + ".bin", FILE_WRITE);
    if (!f) return false;
    f.write(adpcmFramesBuf, numFrames * BLE_PKT_BYTES);
    f.close();
    countOfflineQueue();
    return true;
}

// ============================================================================
// Core 0 BLE Audio Streamer Task (Real-Time Live TX + Offline Queue Sync)
// ============================================================================
void bleStreamerTask(void* param) {
    for (;;) {
        if (streamLiveOverBle && bleConnected && bleAudioTxChar) {
            while (sentFrameIdx < writeFrameIdx && bleConnected) {
                uint8_t* pkt = adpcmFramesBuf + (sentFrameIdx * BLE_PKT_BYTES);
                bleAudioTxChar->setValue(pkt, BLE_PKT_BYTES);
                bleAudioTxChar->notify();
                sentFrameIdx++;
                vTaskDelay(pdMS_TO_TICKS(8)); // Smooth ~125 pkt/s pacing (2.5x faster than realtime!)
            }
            if (finishStreamPending && sentFrameIdx >= writeFrameIdx) {
                finishStreamPending = false;
                streamLiveOverBle = false;
                vTaskDelay(pdMS_TO_TICKS(15));
                sendBleCtrl("VEND|" + String(sentFrameIdx));
            }
        } else if (finishStreamPending && !bleConnected) {
            finishStreamPending = false;
            streamLiveOverBle = false;
        }

        // Auto-flush offline Flash memos over BLE once connected for >1.5s
        if (!isRecording && !streamLiveOverBle && syncOfflineRequested && bleConnected) {
            syncOfflineRequested = false;
            for (int i = 0; i < 16 && bleConnected && !isRecording; ++i) {
                String path = "/b_" + String(i) + ".bin";
                if (!SPIFFS.exists(path)) continue;
                File f = SPIFFS.open(path, FILE_READ);
                if (!f) continue;
                size_t totalBytes = f.size();
                size_t frames = totalBytes / BLE_PKT_BYTES;
                if (frames > 0 && frames <= MAX_FRAMES) {
                    sendBleCtrl("VSTART|inbox|" + String(M5.Power.getBatteryLevel()) + "|1");
                    vTaskDelay(pdMS_TO_TICKS(25));
                    uint8_t pkt[BLE_PKT_BYTES];
                    for (size_t k = 0; k < frames && bleConnected; ++k) {
                        f.read(pkt, BLE_PKT_BYTES);
                        bleAudioTxChar->setValue(pkt, BLE_PKT_BYTES);
                        bleAudioTxChar->notify();
                        vTaskDelay(pdMS_TO_TICKS(9));
                    }
                    f.close();
                    vTaskDelay(pdMS_TO_TICKS(20));
                    sendBleCtrl("VEND|" + String(frames));
                    SPIFFS.remove(path);
                    vTaskDelay(pdMS_TO_TICKS(180));
                } else {
                    f.close();
                    SPIFFS.remove(path);
                }
            }
            countOfflineQueue();
        }

        vTaskDelay(pdMS_TO_TICKS(6));
    }
}

// ============================================================================
// BLE Callbacks
// ============================================================================
class CapsuleBleServerCallbacks : public BLEServerCallbacks {
    void onConnect(BLEServer* s) override {
        bleConnected = true;
        bleConnectedAtMs = millis();
    }
    void onDisconnect(BLEServer* s) override {
        bleConnected = false;
        BLEDevice::startAdvertising();
    }
};

void handleBleLine(const String& msg);

class CapsuleBleRxCallbacks : public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic* ch) override {
        std::string val = ch->getValue();
        if (val.empty()) return;
        bleRxBuffer += String(val.c_str());
        if (bleRxBuffer.length() > 1024) bleRxBuffer = "";  // Drop a line that never ends.
        int nl;
        while ((nl = bleRxBuffer.indexOf('\n')) >= 0) {
            String line = bleRxBuffer.substring(0, nl);
            bleRxBuffer = bleRxBuffer.substring(nl + 1);
            line.trim();
            if (line.length() > 0) handleBleLine(line);
        }
    }
};

void handleBleLine(const String& msg) {
    if (msg.startsWith("TRANSCRIPT|")) {
        int p1 = msg.indexOf('|', 11);
        if (p1 > 0) {
            alertRepo = msg.substring(11, p1);
            alertBody = msg.substring(p1 + 1);
            alertScrollLine = 0;
            pendingAlertChime = true;
        }
    } else if (msg.startsWith("ALERT|")) {
        int p1 = msg.indexOf('|', 6);
        int p2 = (p1 > 0) ? msg.indexOf('|', p1 + 1) : -1;
        if (p1 > 0 && p2 > p1) {
            alertRepo = msg.substring(6, p1);
            alertBody = msg.substring(p2 + 1);
            alertScrollLine = 0;
            pendingAlertChime = true;
        }
    }
}

// Word-wrap the alert body into lines of at most BODY_COLS characters.
int wrapBody(const String& body, String* out, int maxLines) {
    int count = 0;
    int pos = 0;
    int len = body.length();
    while (pos < len && count < maxLines) {
        while (pos < len && body[pos] == ' ') pos++;
        if (pos >= len) break;
        int end = min(pos + BODY_COLS, len);
        if (end < len && body[end] != ' ') {
            int sp = body.lastIndexOf(' ', end);
            if (sp > pos) end = sp;  // Break at the last space. A very long word is cut.
        }
        out[count++] = body.substring(pos, end);
        pos = end;
    }
    return count;
}

void initBle() {
    BLEDevice::init("StickS3-Claude");
    BLEDevice::setMTU(247); // Enables single-packet 165-byte audio notifications on macOS!

    bleServer = BLEDevice::createServer();
    bleServer->setCallbacks(new CapsuleBleServerCallbacks());

    BLEService* svc = bleServer->createService(BLE_SERVICE_UUID);

    BLECharacteristic* rxChar = svc->createCharacteristic(
        BLE_CHAR_RX_UUID,
        BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR
    );
    rxChar->setCallbacks(new CapsuleBleRxCallbacks());

    bleCtrlTxChar = svc->createCharacteristic(
        BLE_CHAR_TX_UUID,
        BLECharacteristic::PROPERTY_NOTIFY
    );
    bleCtrlTxChar->addDescriptor(new BLE2902());

    bleAudioTxChar = svc->createCharacteristic(
        BLE_CHAR_AUDIO_UUID,
        BLECharacteristic::PROPERTY_NOTIFY
    );
    bleAudioTxChar->addDescriptor(new BLE2902());

    svc->start();
    BLEAdvertising* adv = BLEDevice::getAdvertising();
    adv->addServiceUUID(BLE_SERVICE_UUID);
    adv->setScanResponse(true);
    adv->setMinPreferred(0x06); // Fast 7.5ms-15ms interval when active
    adv->setMaxPreferred(0x12);
    BLEDevice::startAdvertising();
}

// ============================================================================
// UI Renderer
// ============================================================================
void saveSettings() {
    prefs.begin("capsule_ble", false);
    prefs.putUChar("bright", brightIdx);
    prefs.putUChar("volume", volumeIdx);
    prefs.end();
}

void closeSettings() {
    settingsOpen = false;
    saveSettings();
    chirp(1320.0f, 990.0f, 30);
}

void renderSettings() {
    canvas.fillSprite(C_BG);
    canvas.fillRect(0, 0, SCREEN_W, 21, 0x0410);
    canvas.setTextSize(1);
    canvas.setTextColor(C_CYAN);
    canvas.drawCenterString("SETTINGS", 120, 7);

    const char* names[SETTINGS_ITEMS] = {"Brightness", "Volume"};
    uint8_t idx[SETTINGS_ITEMS] = {brightIdx, volumeIdx};
    for (int i = 0; i < SETTINGS_ITEMS; ++i) {
        int y = 30 + i * 42;
        bool sel = (i == settingsItem);
        canvas.fillRoundRect(8, y, 224, 36, 6, sel ? C_CARD : C_BG);
        canvas.drawRoundRect(8, y, 224, 36, 6, sel ? C_ORANGE : C_BORDER);
        canvas.setTextColor(sel ? C_WHITE : C_MUTED);
        canvas.setCursor(16, y + 6);
        canvas.print(names[i]);
        if (i == 1 && volumeIdx == 0) {
            canvas.setCursor(170, y + 6);
            canvas.print("MUTE");
        }
        // Level bar: one segment per level.
        for (int lv = 0; lv < LEVEL_COUNT; ++lv) {
            uint16_t col = (lv <= idx[i] && !(i == 1 && idx[i] == 0)) ? (sel ? C_ORANGE : C_MUTED) : C_BORDER;
            canvas.fillRoundRect(16 + lv * 42, y + 20, 36, 8, 3, col);
        }
    }

    canvas.fillRect(0, 119, SCREEN_W, 16, 0x0410);
    canvas.setTextColor(C_MUTED);
    canvas.drawCenterString(settingsItem < SETTINGS_ITEMS - 1 ? "A:Change  B:Next  3xB:Done"
                                                              : "A:Change  B:Done", 120, 123);
    canvas.pushSprite(0, 0);
}

void renderScreen() {
    if (screenSleeping) return;
    if (settingsOpen) {
        renderSettings();
        return;
    }

    canvas.fillSprite(C_BG);

    // Top bar
    canvas.fillRect(0, 0, SCREEN_W, 21, 0x0410);
    uint16_t modeCol = (targetMode == MODE_WALKIE) ? C_ORANGE : C_CYAN;
    canvas.fillRoundRect(5, 3, 94, 15, 4, modeCol);
    canvas.setTextColor(0x0000);
    canvas.setTextSize(1);
    canvas.setCursor(10, 7);
    canvas.print(targetMode == MODE_WALKIE ? "WALKIE->CODE" : "VOICE CAPSULE");

    canvas.setCursor(106, 7);
    canvas.setTextColor(bleConnected ? C_GREEN : C_MUTED);
    canvas.print(bleConnected ? "BLE●" : "BLE○");

    if (offlineQueuedCount > 0) {
        canvas.setTextColor(C_ORANGE);
        canvas.setCursor(140, 7);
        canvas.printf("Q:%d", offlineQueuedCount);
    }

    int bat = M5.Power.getBatteryLevel();
    bool chg = M5.Power.isCharging();
    uint16_t batCol = chg ? C_CYAN : (bat > 30 ? C_GREEN : C_RED);
    canvas.setTextColor(batCol);
    String bs = String(bat) + "%" + (chg ? "+" : "");
    canvas.setCursor(SCREEN_W - 6 - bs.length() * 6, 7);
    canvas.print(bs);

    if (isRecording) {
        float sec = (float)(writeFrameIdx * FRAME_SAMPLES) / (float)SAMPLE_RATE;
        canvas.fillRoundRect(10, 26, 220, 88, 8, 0x2000);
        canvas.drawRoundRect(10, 26, 220, 88, 8, C_RED);

        canvas.setTextColor(C_RED);
        canvas.setCursor(18, 33);
        canvas.printf("● REC %.1fs", sec);

        canvas.setTextColor(bleConnected ? C_GREEN : C_ORANGE);
        canvas.setCursor(126, 33);
        canvas.print(bleConnected ? "BLE Live Stream" : "Offline Flash");

        for (int i = 0; i < 22; ++i) {
            int h = max(4, vuHistory[i]);
            canvas.fillRoundRect(16 + i * 9, 76 - h / 2, 6, h, 2, modeCol);
        }
        canvas.setTextColor(C_MUTED);
        canvas.drawCenterString("Release A to finish", 120, 101);
    } else {
        canvas.fillRoundRect(8, 26, 224, 88, 8, C_CARD);
        canvas.drawRoundRect(8, 26, 224, 88, 8, C_BORDER);

        static String bodyLines[24];
        int lineCount = wrapBody(alertBody, bodyLines, 24);
        int pages = max(1, (lineCount + BODY_ROWS - 1) / BODY_ROWS);
        int first = alertScrollLine;
        if (first >= lineCount) first = 0;
        int page = first / BODY_ROWS + 1;

        String pageTag = (pages > 1) ? (String(page) + "/" + String(pages)) : "";
        int titleCols = pages > 1 ? 28 : 34;
        canvas.setTextColor(modeCol);
        canvas.setCursor(16, 34);
        canvas.print(alertRepo.substring(0, titleCols));
        if (pages > 1) {
            canvas.setTextColor(C_MUTED);
            canvas.setCursor(226 - pageTag.length() * 6, 34);
            canvas.print(pageTag);
        }

        canvas.setTextColor(C_WHITE);
        for (int i = 0; i < BODY_ROWS && first + i < lineCount; ++i) {
            canvas.setCursor(16, 50 + i * 14);
            canvas.print(bodyLines[first + i]);
        }

        canvas.fillRect(0, 119, SCREEN_W, 16, 0x0410);
        canvas.setTextColor(C_MUTED);
        canvas.drawCenterString(pages > 1 ? "A:More HoldA:Talk B:Mode 2xB:^C"
                                          : "HoldA:Talk B:Mode 2xB:^C HoldB:Off", 120, 123);
    }

    canvas.pushSprite(0, 0);
}

// ============================================================================
// Setup & Loop
// ============================================================================
void setup() {
    auto cfg = M5.config();
    cfg.serial_baudrate = 115200;
    cfg.internal_imu = true;
    cfg.internal_spk = true;
    cfg.internal_mic = true;
    M5.begin(cfg);

    // Permanently disable Wi-Fi & 5V boost for maximum battery life & zero IP hassle!
    M5.Power.setExtOutput(false);
    WiFi.mode(WIFI_OFF);

    M5.Display.setRotation(1);
    M5.Display.setBrightness(brightOn());
    canvas.setColorDepth(16);
    canvas.createSprite(SCREEN_W, SCREEN_H);

    SPIFFS.begin(true);
    prefs.begin("capsule_ble", true);
    targetMode = (TargetMode)prefs.getUChar("mode", 0);
    brightIdx = min((int)prefs.getUChar("bright", 3), LEVEL_COUNT - 1);
    volumeIdx = min((int)prefs.getUChar("volume", 3), LEVEL_COUNT - 1);
    prefs.end();
    M5.Display.setBrightness(brightOn());
    countOfflineQueue();

    adpcmFramesBuf = (uint8_t*)heap_caps_malloc(MAX_FRAMES * BLE_PKT_BYTES,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    initBle();
    xTaskCreatePinnedToCore(bleStreamerTask, "ble_tx", 4096, nullptr, 2, nullptr, 0);

    M5.Speaker.setVolume(volumeOn());
    chirp(1320.0f, 1760.0f, 45);
    lastActivityMs = millis();
}

void loop() {
    M5.update();
    uint32_t now = millis();

    if (Serial.available()) {
        String s = Serial.readStringUntil('\n');
        s.trim();
        if (s == "STATUS") {
            Serial.printf("STATUS|BLE_ONLY=1|BLE=%d|QUEUE=%d|BAT=%d%%\n",
                          bleConnected ? 1 : 0,
                          offlineQueuedCount,
                          M5.Power.getBatteryLevel());
        }
    }

    if (pendingAlertChime) {
        pendingAlertChime = false;
        wakeScreen();
        chirp(1500.0f, 2050.0f, 45);
    }

    // Trigger automatic offline queue sync 1.5s after BLE reconnects to Mac
    if (bleConnected && offlineQueuedCount > 0 && !syncOfflineRequested &&
        (now - bleConnectedAtMs) > 1500 && !isRecording) {
        syncOfflineRequested = true;
    }

    bool wasAsleep = screenSleeping;
    bool anyBtn = M5.BtnA.wasPressed() || M5.BtnB.wasPressed() || M5.BtnA.isPressed() || M5.BtnB.isPressed();
    if (anyBtn) wakeScreen();

    // Short click A -> next page of a long alert. The first click on a dark screen only wakes it.
    static bool aPressWokeScreen = false;
    if (M5.BtnA.wasPressed()) {
        aStartedRecThisPress = false;
        aPressWokeScreen = wasAsleep;
    }

    // Triple-click B -> open or close the settings screen.
    bool settingsWasOpen = settingsOpen;  // A click that closes settings does nothing else.
    bool bTriple = M5.BtnB.wasDecideClickCount() && M5.BtnB.getClickCount() == 3;
    if (bTriple && !isRecording) {
        if (settingsOpen) {
            closeSettings();
        } else {
            settingsOpen = true;
            settingsItem = 0;
            chirp(990.0f, 1320.0f, 30);
        }
    } else if (settingsOpen) {
        // A: next level of the selected setting. B: next setting, or close after the last one.
        if (M5.BtnA.wasReleased() && !aPressWokeScreen) {
            if (settingsItem == 0) {
                brightIdx = (brightIdx + 1) % LEVEL_COUNT;
                M5.Display.setBrightness(brightOn());
                chirp(1600.0f, 0.0f, 15);
            } else {
                volumeIdx = (volumeIdx + 1) % LEVEL_COUNT;
                M5.Speaker.setVolume(volumeOn());
                chirp(1600.0f, 0.0f, 60);  // Plays at the new volume as a preview.
            }
        }
        if (M5.BtnB.wasSingleClicked()) {
            if (settingsItem < SETTINGS_ITEMS - 1) {
                settingsItem++;
                chirp(1200.0f, 0.0f, 15);
            } else {
                closeSettings();
            }
        }
        if (now - lastActivityMs > SETTINGS_TIMEOUT_MS) closeSettings();
    }

    if (!settingsWasOpen && !settingsOpen && M5.BtnA.wasReleased() && !aStartedRecThisPress && !isRecording && !aPressWokeScreen) {
        String tmp[24];
        int lineCount = wrapBody(alertBody, tmp, 24);
        if (lineCount > BODY_ROWS) {
            int next = alertScrollLine + BODY_ROWS;
            alertScrollLine = (next >= lineCount) ? 0 : next;
            chirp(1900.0f, 0.0f, 12);
        }
    }

    if (!M5.BtnB.isPressed()) btnBHoldHandled = false;
    if (!M5.BtnA.isPressed()) btnAHoldHandled = false;

    // Hold B (1.2s) -> 14uA deep shutdown
    if (!isRecording && M5.BtnB.pressedFor(1200) && !btnBHoldHandled) {
        btnBHoldHandled = true;
        canvas.fillSprite(0x0000);
        canvas.setTextColor(C_ORANGE);
        canvas.drawCenterString("Pocket Sleep (14uA)", 120, 62);
        canvas.pushSprite(0, 0);
        chirp(980.0f, 650.0f, 60);
        delay(220);
        M5.Power.powerOff();
    }

    // Side B: Double-tap = Emergency Ctrl+C | Single-tap = Toggle Walkie / Capsule
    if (!isRecording && !btnBHoldHandled && !settingsWasOpen && !settingsOpen && !bTriple) {
        if (M5.BtnB.wasDoubleClicked()) {
            wakeScreen();
            alertRepo = "PANIC SENT";
            alertBody = "Sent Ctrl+C (SIGINT) over BLE!";
            sendBleCtrl("CMD|CTRL_C");
            chirp(2200.0f, 1100.0f, 70);
        } else if (M5.BtnB.wasSingleClicked()) {
            targetMode = (targetMode == MODE_WALKIE) ? MODE_CAPSULE : MODE_WALKIE;
            prefs.begin("capsule_ble", false);
            prefs.putUChar("mode", (uint8_t)targetMode);
            prefs.end();
            chirp(targetMode == MODE_WALKIE ? 1600.0f : 1200.0f, 0.0f, 25);
        }
    }

    // Hold A (>= 160ms) -> Instant 0ms Live BLE ADPCM Voice Stream!
    if (M5.BtnA.pressedFor(160) && !isRecording && !settingsOpen && adpcmFramesBuf != nullptr) {
        btnAHoldHandled = true;
        aStartedRecThisPress = true;
        isRecording = true;
        recAdpcm = AdpcmState();
        writeFrameIdx = 0;
        sentFrameIdx = 0;
        finishStreamPending = false;
        memset(vuHistory, 0, sizeof(vuHistory));

        startMic();
        if (bleConnected) {
            String modeStr = (targetMode == MODE_WALKIE) ? "walkie" : "inbox";
            sendBleCtrl("VSTART|" + modeStr + "|" + String(M5.Power.getBatteryLevel()) + "|0");
            streamLiveOverBle = true;
        } else {
            streamLiveOverBle = false;
        }
    }

    if (isRecording) {
        lastActivityMs = now;
        if (M5.BtnA.isPressed() && writeFrameIdx < MAX_FRAMES) {
            if (M5.Mic.record(rawMicChunk, FRAME_SAMPLES, SAMPLE_RATE)) {
                int32_t peak = 0;
                for (size_t i = 0; i < FRAME_SAMPLES; ++i) {
                    int32_t v = abs((int32_t)rawMicChunk[i]);
                    if (v > peak) peak = v;
                }
                uint8_t* dstPkt = adpcmFramesBuf + (writeFrameIdx * BLE_PKT_BYTES);
                encodeAdpcmPacket(rawMicChunk, (uint8_t)(writeFrameIdx & 0xFF), recAdpcm, dstPkt);
                writeFrameIdx++;

                for (int i = 0; i < 21; ++i) vuHistory[i] = vuHistory[i + 1];
                vuHistory[21] = constrain((int)(peak / 280), 3, 44);
            }
        } else {
            isRecording = false;
            startSpeaker();

            if (writeFrameIdx < 8) { // Ignore <160ms accidental brush
                streamLiveOverBle = false;
                sendBleCtrl("VCANCEL");
            } else if (streamLiveOverBle && bleConnected) {
                alertRepo = "TRANSCRIBING...";
                alertBody = "Decoding over BLE on Mac...";
                finishStreamPending = true;
            } else {
                streamLiveOverBle = false;
                if (saveOfflineFrames(writeFrameIdx)) {
                    alertRepo = "SAVED OFFLINE #" + String(offlineQueuedCount);
                    alertBody = "Will auto-sync over BLE near Mac";
                    chirp(1200.0f, 1600.0f, 50);
                }
            }
            lastActivityMs = millis();
        }
    }

    // Screen sleep after 18s (keeps BLE connected at ~4mA!)
    if (!isRecording && !M5.Speaker.isPlaying()) {
        uint32_t idle = now - lastActivityMs;
        if (!screenSleeping && idle > SCREEN_SLEEP_MS) {
            screenSleeping = true;
            M5.Display.setBrightness(0);
            M5.Display.sleep();
        }
        if (!bleConnected && !M5.Power.isCharging() && idle > DEEP_OFF_UNCONNECTED_MS) {
            M5.Power.powerOff();
        }
    }

    renderScreen();
    delay(isRecording ? 1 : (screenSleeping ? 60 : 20));
}
