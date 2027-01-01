// LXMF Messenger for LilyGO T-Deck Plus
// Complete LXMF messaging application with LVGL UI

#include <Arduino.h>

#ifdef PYXIS_TEST_HOOKS
#ifndef PYXIS_TEST_TCP_HOST
#define PYXIS_TEST_TCP_HOST ""
#endif
#ifndef PYXIS_TEST_TCP_PORT
#define PYXIS_TEST_TCP_PORT ""
#endif
#endif
#include <Wire.h>
#include <SD.h>
#include <FS.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <time.h>
#include <sys/time.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <esp_ota_ops.h>
#include <new>  // placement new
#include <soc/rtc_cntl_reg.h>

#include "storage/LittleFSInitializationPolicy.h"

// Reticulum
#include <microReticulum/Reticulum.h>
#include <microReticulum/Utilities/OS.h>
#ifdef PYXIS_NOMAD_LINK_DIAGNOSTIC
#include <microReticulum/Cryptography/Ed25519.h>
#include <microReticulum/Cryptography/HKDF.h>
#include <microReticulum/Cryptography/X25519.h>
#endif

// Filesystem
// Was: <UniversalFileSystem.h> (pyxis-provided RNS::FileSystem wrapper).
// Post-graft: microStore ships filesystem adapters; we use LittleFS via
// -DUSTORE_USE_LITTLEFS. LittleFS replaced SPIFFS for the persistent
// path table because SPIFFS chokes on sustained writes (its GC stalls
// the FS for hundreds of ms during block erase) — under live announce
// flood, SPIFFS's flush_buffer() returns false from FileStore::put,
// surfacing as "Failed to add destination to path table" spam.
// LittleFS reuses the same persistent partition (label "spiffs"). Mount
// failures must never format it: the partition contains user conversations.
#include <microStore/Adapters/LittleFSFileSystem.h>
#include <microReticulum/Identity.h>
#include <microReticulum/Destination.h>
#include <microReticulum/Transport.h>
#include <microReticulum/Interface.h>

// TCP Client Interface
#include "TCPClientInterface.h"

// LoRa Interface
#include "SX1262Interface.h"

// Auto Interface (IPv6 peer discovery)
#include "AutoInterface.h"

// BLE Mesh Interface
#include "BLEInterface.h"

// LXMF
#include <LXMF/LXMRouter.h>
#include <LXMF/MessageStore.h>
#include <LXMF/PropagationNodeManager.h>

#ifdef PYXIS_TEST_HOOKS
#include "pyxis_test_hooks.h"
#endif

// Hardware drivers
#include <Hardware/TDeck/Config.h>
#include <Hardware/TDeck/Display.h>
#include <Hardware/TDeck/Keyboard.h>
#include <Hardware/TDeck/Touch.h>
#include <Hardware/TDeck/Trackball.h>

// GPS
#include <TinyGPSPlus.h>

// UI
#include <UI/LVGL/LVGLInit.h>
#include <UI/LVGL/LVGLLock.h>
#include <UI/LXMF/UIManager.h>
#include <UI/LXMF/RouterLock.h>
#include <UI/LXMF/SettingsScreen.h>

// Audio notifications
#include "Tone.h"

// Logging
#include <microReticulum/Log.h>

// SD Card access and logging
#include <Hardware/TDeck/SDAccess.h>
#include <Hardware/TDeck/SDArchiveFileSystem.h>
#include <Hardware/TDeck/SDLogger.h>

// OTA flashing
#include <ArduinoOTA.h>

// UDP log broadcasting (POSIX socket — avoids WiFiUDP's per-packet heap allocation)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>

// These headers provide no-op macros when their release flags are disabled.
#include <Instrumentation/MemoryMonitor.h>
#include <Instrumentation/BootProfiler.h>
#include <Instrumentation/StackTelemetry.h>

// Firmware version for web flasher detection
#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "dev"
#endif
#define FIRMWARE_NAME "Pyxis"

using namespace RNS;
using namespace LXMF;
using namespace Hardware::TDeck;

// Application settings (loaded from NVS)
UI::LXMF::AppSettings app_settings;

// Global instances
Reticulum* reticulum = nullptr;
Identity* identity = nullptr;
LXMRouter* router = nullptr;
MessageStore* message_store = nullptr;
PropagationNodeManager* propagation_manager = nullptr;
UI::LXMF::UIManager* ui_manager = nullptr;
bool location_filesystem_available = false;

#ifdef PYXIS_TEST_HOOKS
static void test_sent_state_update(const RNS::Bytes& hash,
                                   LXMF::Type::Message::State state);
#endif
TCPClientInterface* tcp_interface_impl = nullptr;
Interface* tcp_interface = nullptr;
bool tcp_interface_registered = false;
SX1262Interface* lora_interface_impl = nullptr;
Interface* lora_interface = nullptr;
AutoInterface* auto_interface_impl = nullptr;
Interface* auto_interface = nullptr;
BLEInterface* ble_interface_impl = nullptr;
Interface* ble_interface = nullptr;
static bool persistent_storage_ready = false;
static bool storage_recovery_mode = false;

// Timing
uint32_t last_ui_update = 0;
uint32_t last_announce = 0;
uint32_t last_sync = 0;
uint32_t last_status_check = 0;
const uint32_t STATUS_CHECK_INTERVAL = 1000;  // 1 second

void announce_reachable_destinations() {
    if (!router) return;

    router->announce();
    if (ui_manager) {
        ui_manager->announce_lxst();
    }
    last_announce = millis();
}
const uint32_t INITIAL_SYNC_DELAY = 45000;    // 45 seconds after boot before first sync
bool initial_sync_done = false;

// Connection tracking
bool last_tcp_online = false;
bool last_lora_online = false;
bool last_wifi_connected = false;

// Pending WiFi reconnect (deferred from LVGL task to main loop)
volatile bool wifi_reconnect_pending = false;
String pending_wifi_ssid;
String pending_wifi_password;

// UDP log broadcasting (POSIX socket — no per-packet heap allocation)
// WiFiUDP::beginPacket() does new char[1460] on every call, causing severe
// heap fragmentation over time. A raw POSIX socket with sendto() avoids this.
#ifdef PYXIS_TEST_HOOKS
static int udp_log_sock = -1;
static struct sockaddr_in udp_log_dest;
static bool udp_log_ready = false;
#endif

// Crash-phase evidence that survives panic/watchdog resets without writing
// flash from the real-time audio task.
RTC_NOINIT_ATTR static uint32_t g_audio_phase_magic;
RTC_NOINIT_ATTR static uint32_t g_audio_phase;
static constexpr uint32_t AUDIO_PHASE_MAGIC = 0x50595841;
static esp_reset_reason_t g_boot_reset_reason = ESP_RST_UNKNOWN;
static uint8_t g_boot_lxst_step = 0;
static uint32_t g_boot_lxst_heap = 0;
static uint32_t g_boot_lxst_stack = 0;
static bool g_boot_lxst_stack_legacy = false;

extern "C" void pyxis_audio_phase(uint32_t phase) {
    g_audio_phase = phase;
    g_audio_phase_magic = AUDIO_PHASE_MAGIC;
}

#ifdef PYXIS_TEST_HOOKS
static void udp_log_init() {
    if (udp_log_sock >= 0) close(udp_log_sock);  // Re-init safe
    udp_log_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp_log_sock < 0) return;

    // Non-blocking so sendto() never stalls the log path
    int flags = fcntl(udp_log_sock, F_GETFL, 0);
    fcntl(udp_log_sock, F_SETFL, flags | O_NONBLOCK);

    // Multicast TTL = 1 (local network only)
    uint8_t ttl = 1;
    setsockopt(udp_log_sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    // Bind multicast output to the WiFi station interface — without this,
    // lwIP doesn't know which interface to send multicast packets on.
    struct in_addr iface;
    iface.s_addr = (uint32_t)WiFi.localIP();
    setsockopt(udp_log_sock, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof(iface));

    memset(&udp_log_dest, 0, sizeof(udp_log_dest));
    udp_log_dest.sin_family = AF_INET;
    udp_log_dest.sin_port = htons(9999);
#ifdef PYXIS_TEST_HOOKS
    // Diagnostic builds send logs directly to the configured harness host.
    // Multicast delivery can disappear after OTA on dual-interface macOS hosts,
    // while unicast gives the input-source capture a deterministic destination.
    const char* diagnostic_host = PYXIS_TEST_TCP_HOST;
    if (diagnostic_host && diagnostic_host[0] != '\0') {
        udp_log_dest.sin_addr.s_addr = inet_addr(diagnostic_host);
    } else {
        udp_log_dest.sin_addr.s_addr = inet_addr("239.0.99.99");
    }
#else
    udp_log_dest.sin_addr.s_addr = inet_addr("239.0.99.99");
#endif
}

// UDP send — no locking needed.  sendto() is non-blocking (O_NONBLOCK) and
// lwIP's internal TCPIP core lock serializes concurrent calls.  Worst case
// on contention: EAGAIN/ENOMEM and the packet is dropped (acceptable for logs).
static void udp_send(const char* msg, size_t len) {
    // udp_log_ready is cleared before managed disconnects and the socket is
    // non-blocking. Do not query the WiFi status accessor from the log callback:
    // the just-connected path can still own the WiFi mutex and deadlock loopTask.
    if (udp_log_sock < 0 || !udp_log_ready) return;
    sendto(udp_log_sock, msg, len, 0,
           (struct sockaddr*)&udp_log_dest, sizeof(udp_log_dest));
}
#endif

// Global log function callable from any module. Production is wired-only;
// diagnostic firmware may additionally use its UDP harness transport.
extern "C" void pyxis_log(const char* msg) {
    Serial.println(msg);
#ifdef PYXIS_TEST_HOOKS
    if (udp_log_ready) {
        udp_send(msg, strlen(msg));
    }
#endif
}

#ifdef PYXIS_TEST_HOOKS
// --- Audio loopback PCM dump (test harness) ---------------------------------
// In LOOPBACK test mode the decoded PCM is streamed over a SECOND multicast
// destination (239.0.99.99:9998) so the Mac harness can score voice quality.
// Reuses udp_log_sock — it's already bound to the WiFi station interface for
// multicast output (IP_MULTICAST_IF set in udp_log_init), so we only need a
// second dest sockaddr. The group/port are interface-independent, so this dest
// survives WiFi reconnects (which only re-bind the socket, not the dest).
static struct sockaddr_in udp_audio_dest;
static bool udp_audio_dest_ready = false;
static volatile bool g_audio_dump_armed = false;
static uint32_t g_audio_dump_offset = 0;
// When true, the capture task dumps the RAW de-interleaved mic PCM (pre-filter,
// pre-codec) over UDP and the playback path SKIPS its decoded-PCM dump, so the
// harness sees exactly what the ES7210 produces, isolated from the codec.
static volatile bool g_rawmic_mode = false;
extern "C" bool pyxis_rawmic_mode() { return g_rawmic_mode; }
// Which pipeline stage the raw-mic tap dumps: 0=raw I2S (16kHz interleaved),
// 1=post-decimate pre-filter (8kHz), 2=post-filter pre-codec (8kHz). Lets the
// harness localize where speech is lost in the DSP without reflashing.
static volatile int g_rawmic_stage = 0;
extern "C" int pyxis_rawmic_stage() { return g_rawmic_stage; }
// Runtime ES7210 register poke (defined in es7210.cpp) for the T:REG diagnostic.
extern "C" void pyxis_es7210_write_reg(int addr, int val);
extern "C" int  pyxis_es7210_read_reg(int addr);
// --- Raw-mic recorder: the capture task fills a frame-aligned PSRAM buffer in order
// (no UDP loss / offset / de-interleave fragility), then T:DUMPREC transfers it over the
// reliable USB-serial link as checksummed hex. ---
static int16_t* g_rec_buf = nullptr;
static volatile uint32_t g_rec_cap = 0, g_rec_pos = 0;
static volatile bool g_rec_active = false;
static SemaphoreHandle_t g_rec_mutex = nullptr;
extern "C" bool pyxis_record_active() {
    if (!g_rec_mutex) return false;
    if (xSemaphoreTake(g_rec_mutex, portMAX_DELAY) != pdTRUE) return false;
    bool active = g_rec_active;
    xSemaphoreGive(g_rec_mutex);
    return active;
}
extern "C" void pyxis_record_write_ch0(const int16_t* readBuf, int samplesRead) {
    if (!g_rec_mutex) return;
    if (xSemaphoreTake(g_rec_mutex, portMAX_DELAY) != pdTRUE) return;
    if (!g_rec_active || !g_rec_buf) {
        xSemaphoreGive(g_rec_mutex);
        return;
    }
    // Record the FULL interleaved read (both TDM channels) so the harness can de-interleave
    // CH0 (even) AND CH1 (odd) offboard and check which channel actually carries the voice.
    for (int i = 0; g_rec_active && i < samplesRead; i++) {
        if (g_rec_pos >= g_rec_cap) {
            g_rec_active = false;
            break;
        }
        g_rec_buf[g_rec_pos++] = readBuf[i];
    }
    if (g_rec_pos >= g_rec_cap) g_rec_active = false;
    xSemaphoreGive(g_rec_mutex);
}

static void udp_audio_dest_init() {
    memset(&udp_audio_dest, 0, sizeof(udp_audio_dest));
    udp_audio_dest.sin_family = AF_INET;
    udp_audio_dest.sin_port = htons(9998);
    udp_audio_dest.sin_addr.s_addr = inet_addr("239.0.99.99");
    udp_audio_dest_ready = true;
}

// Same guards as udp_send(): WiFi connected + socket valid + logging ready
// (logging-ready implies the socket was bound to a live WiFi iface).
static void udp_audio_send(const void* data, size_t len) {
    if (udp_log_sock < 0 || !udp_log_ready) return;
    if (!udp_audio_dest_ready) udp_audio_dest_init();
    sendto(udp_log_sock, data, len, 0,
           (struct sockaddr*)&udp_audio_dest, sizeof(udp_audio_dest));
}

// Arm/disarm the decoded-PCM dump. Arming resets the running byte offset to 0.
extern "C" void pyxis_audio_dump_arm(bool on) {
    if (on) {
        g_audio_dump_offset = 0;
        if (!udp_audio_dest_ready) udp_audio_dest_init();
    }
    g_audio_dump_armed = on;
}

// Dump decoded PCM (int16 LE mono @ 8 kHz). Self-gates on the arm flag and is
// a cheap early-return when disarmed. Chunks into datagrams whose payload is
// [uint32 LE byte_offset][<=1280 PCM bytes] (<=1284 total), advancing the
// running offset by the number of PCM bytes emitted.
extern "C" void pyxis_audio_dump(const void* pcm, size_t bytes) {
    if (!g_audio_dump_armed || pcm == nullptr || bytes == 0) return;
    const uint8_t* p = (const uint8_t*)pcm;
    size_t remaining = bytes;
    while (remaining > 0) {
        size_t chunk = remaining > 1280 ? 1280 : remaining;
        uint8_t dgram[1284];
        uint32_t off = g_audio_dump_offset;
        dgram[0] = (uint8_t)(off & 0xFF);
        dgram[1] = (uint8_t)((off >> 8) & 0xFF);
        dgram[2] = (uint8_t)((off >> 16) & 0xFF);
        dgram[3] = (uint8_t)((off >> 24) & 0xFF);
        memcpy(dgram + 4, p, chunk);
        udp_audio_send(dgram, chunk + 4);
        p += chunk;
        remaining -= chunk;
        g_audio_dump_offset += (uint32_t)chunk;
    }
}
#else
// Production keeps only ABI-compatible constant-time stubs used by the audio
// pipeline. Diagnostic state, buffers, multicast output, register access and
// recorder synchronization are absent from the image.
extern "C" bool pyxis_rawmic_mode() { return false; }
extern "C" int pyxis_rawmic_stage() { return 0; }
extern "C" bool pyxis_record_active() { return false; }
extern "C" void pyxis_record_write_ch0(const int16_t*, int) {}
extern "C" void pyxis_audio_dump_arm(bool) {}
extern "C" void pyxis_audio_dump(const void*, size_t) {}
#endif

// Forward declarations
void start_tcp_interface();
void create_tcp_interface();
void start_auto_interface();
void on_wifi_connected();

// Screen timeout
bool screen_off = false;
uint8_t saved_brightness = 180;  // Save brightness before turning off
uint32_t screen_off_time = 0;    // millis() when screen was turned off

// Keyboard backlight timeout (5 seconds)
static const uint32_t KB_LIGHT_TIMEOUT_MS = 5000;
static uint32_t last_keypress_time = 0;
static bool kb_light_on = false;

// GPS
TinyGPSPlus gps;
HardwareSerial GPSSerial(1);  // UART1 for GPS
bool gps_time_synced = false;

/**
 * Calculate timezone offset from longitude
 * Each 15 degrees of longitude = 1 hour offset from UTC
 * Positive = East of Greenwich (ahead of UTC)
 * Negative = West of Greenwich (behind UTC)
 */
int calculate_timezone_offset_hours(double longitude) {
    // Simple calculation: divide longitude by 15, round to nearest hour
    int offset = (int)round(longitude / 15.0);
    // Clamp to valid range (-12 to +14)
    if (offset < -12) offset = -12;
    if (offset > 14) offset = 14;
    return offset;
}

/**
 * Try to sync time from GPS
 * Returns true if successful, false if no valid fix
 */
// --- GPS time-sync quality gate ----------------------------------------------
// The GPS week-number counter rolls over every 1024 weeks (~19.6 years), and an
// un-resolved / cold-start fix can emit a date a full rollover off (e.g. 2046).
// Such bogus dates only appear on weak, un-resolved fixes and don't hold steady,
// so we refuse to set the clock unless we have a real 3D fix (enough satellites,
// good HDOP) whose calendar date has been stable for a few seconds.
static constexpr uint32_t GPS_MIN_SATS = 4;           // a genuine 3D fix
static constexpr double   GPS_MAX_HDOP = 5.0;         // good geometry
static constexpr uint32_t GPS_DATE_STABLE_MS = 3000;  // date must hold this long
static uint32_t g_gps_date_key = 0;          // YYYYMMDD the GPS currently reports
static uint32_t g_gps_date_stable_since = 0; // millis() that date first appeared

// Call after every gps.encode() so date stability is tracked continuously.
static void track_gps_date_stability() {
    if (!gps.date.isValid()) return;
    uint32_t k = gps.date.year() * 10000u + gps.date.month() * 100u + gps.date.day();
    if (k != g_gps_date_key) {
        g_gps_date_key = k;
        g_gps_date_stable_since = millis();
    }
}

// True only when the CURRENT fix is trustworthy enough to set the clock.
static bool gps_fix_is_trustworthy() {
    if (!gps.date.isValid() || !gps.time.isValid() || !gps.location.isValid()) return false;
    if (!gps.satellites.isValid() || gps.satellites.value() < GPS_MIN_SATS) return false;
    if (!gps.hdop.isValid() || gps.hdop.hdop() <= 0.0 || gps.hdop.hdop() > GPS_MAX_HDOP) return false;
    uint32_t k = gps.date.year() * 10000u + gps.date.month() * 100u + gps.date.day();
    if (k != g_gps_date_key) return false;  // date just changed; not yet stable
    return (millis() - g_gps_date_stable_since) >= GPS_DATE_STABLE_MS;
}

bool sync_time_from_gps(uint32_t timeout_ms = 30000) {
    if (timeout_ms > 0) INFO("Attempting GPS time sync...");

    uint32_t start = millis();

    // Wait up to timeout_ms for a trustworthy fix, then set the clock. With
    // timeout_ms == 0 this is NON-BLOCKING: it sets the clock iff the current fix
    // (fed continuously by the main loop) already passes the gate -- which is how
    // the periodic re-sync self-corrects (e.g. basement -> window) without stalling.
    for (;;) {
        while (GPSSerial.available() > 0) {
            gps.encode(GPSSerial.read());
            track_gps_date_stability();
        }
        if (gps_fix_is_trustworthy()) break;
        if (millis() - start >= timeout_ms) {
            if (timeout_ms > 0) WARNING("GPS time not available (no high-quality fix)");
            return false;
        }
        delay(10);
    }

    // Build UTC time from GPS
    struct tm gps_time;
    gps_time.tm_year = gps.date.year() - 1900;
    gps_time.tm_mon = gps.date.month() - 1;
    gps_time.tm_mday = gps.date.day();
    gps_time.tm_hour = gps.time.hour();
    gps_time.tm_min = gps.time.minute();
    gps_time.tm_sec = gps.time.second();
    gps_time.tm_isdst = 0;  // GPS time is UTC, no DST

    // Convert to Unix timestamp. mktime() interprets the struct as LOCAL time and
    // MUTATES it, so TZ must already be UTC on the single call. The old code called
    // mktime() once under the *previous* TZ (corrupting the struct), then again under
    // UTC -> an off-by-DST-offset clock. One call, UTC set first, is correct.
    setenv("TZ", "UTC0", 1);
    tzset();
    time_t gps_unix = mktime(&gps_time);

    // Set the system time
    struct timeval tv;
    tv.tv_sec = gps_unix;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);

    // Timezone from longitude (location is guaranteed valid by the gate). Continental
    // US bands use POSIX strings WITH DST rules, so summer correctly shows EDT/CDT/
    // MDT/PDT instead of standard time. The old code used a raw longitude offset with
    // no DST rule, so e.g. Eastern showed EST in June (1h slow). Outside those bands,
    // fall back to a plain longitude offset (no DST) -- correct for non-DST / non-US
    // regions like Puerto Rico. Arizona (Mountain band, no DST) gets a carve-out below.
    double longitude = gps.location.lng();
    double latitude  = gps.location.lat();
    const char* tz_str;
    char tz_buf[32];
    // Arizona (excl. the Navajo Nation) is MST year-round -- no DST -- AND straddles
    // the Mountain/Pacific longitude boundary, so check its lat/lon box before the
    // longitude bands. Approximate box; the DST-observing Navajo Nation in the NE
    // corner is not separately handled.
    if (latitude >= 31.3 && latitude <= 37.0 && longitude >= -114.9 && longitude <= -109.0)
        tz_str = "MST7";                                                                  // Arizona: no DST
    else if (longitude >= -82.5 && longitude < -67.0)   tz_str = "EST5EDT,M3.2.0,M11.1.0";  // Eastern
    else if (longitude >= -97.5 && longitude < -82.5)   tz_str = "CST6CDT,M3.2.0,M11.1.0";  // Central
    else if (longitude >= -112.5 && longitude < -97.5)  tz_str = "MST7MDT,M3.2.0,M11.1.0";  // Mountain
    else if (longitude >= -127.5 && longitude < -112.5) tz_str = "PST8PDT,M3.2.0,M11.1.0";  // Pacific
    else {
        int tz_offset = calculate_timezone_offset_hours(longitude);  // POSIX = opposite sign
        if (tz_offset >= 0) snprintf(tz_buf, sizeof(tz_buf), "GPS%d", -tz_offset);
        else                snprintf(tz_buf, sizeof(tz_buf), "GPS+%d", -tz_offset);
        tz_str = tz_buf;
    }
    setenv("TZ", tz_str, 1);
    tzset();

    {
        String loc = "  GPS location: " + String(gps.location.lat(), 4) + ", " + String(longitude, 4);
        INFO(loc.c_str());
        String tz = String("  Timezone: ") + tz_str;
        INFO(tz.c_str());
    }

    // Set the time offset for Utilities::OS::time().
    // Derive the current uptime from the SAME 64-bit rolling counter OS::time()
    // uses (ltime() = (high32<<32|low32) + _time_offset), not raw 32-bit
    // millis(). If we used millis() here, then once high32 != 0 (after a
    // millis() rollover, or an erratic screen-off/wake that trips ltime()'s
    // roll-over check) OS::time() would be wrong by high32*49.7 days — surfacing
    // as garbage "Nw ago" timestamps in the conversation list.
    time_t now = time(nullptr);
    uint64_t uptime_ms = RNS::Utilities::OS::ltime() - RNS::Utilities::OS::getTimeOffset();
    uint64_t unix_ms = (uint64_t)now * 1000;
    RNS::Utilities::OS::setTimeOffset(unix_ms - uptime_ms);
    {
        char tbuf[96];
        snprintf(tbuf, sizeof(tbuf), "  GPS time offset set: OS::time()=%lu (unix=%lu)",
                 (unsigned long)RNS::Utilities::OS::time(), (unsigned long)now);
        INFO(tbuf);
    }

    // Display synced time
    struct tm timeinfo;
    getLocalTime(&timeinfo);
    char time_str[64];
    strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S %Z", &timeinfo);
    String msg = "  GPS time synced: " + String(time_str);
    INFO(msg.c_str());

    gps_time_synced = true;
    return true;
}

bool try_l76k_init() {
    // Try to initialize L76K GPS module (matches LilyGo example)
    for (int attempt = 0; attempt < 3; attempt++) {
        // Stop NMEA output temporarily
        GPSSerial.write("$PCAS03,0,0,0,0,0,0,0,0,0,0,,,0,0*02\r\n");
        delay(50);

        // Drain buffer with timeout
        uint32_t timeout = millis() + 500;
        while (GPSSerial.available() && millis() < timeout) {
            GPSSerial.read();
        }
        // Note: Avoid flush() - blocks indefinitely in Arduino Core 3.x if TX can't complete
        delay(100);

        // Request version
        GPSSerial.write("$PCAS06,0*1B\r\n");
        timeout = millis() + 500;
        while (!GPSSerial.available() && millis() < timeout) {
            delay(10);
        }

        if (GPSSerial.available()) {
            String response = GPSSerial.readStringUntil('\n');
            if (response.startsWith("$GPTXT,01,01,02")) {
                INFO("  L76K GPS detected!");
                return true;
            }
        }
        delay(200);
    }
    return false;
}

void setup_gps() {
    INFO("Initializing GPS...");

    String gps_msg = "  GPS UART: ESP32 RX=" + String(Pin::GPS_RX) + ", TX=" + String(Pin::GPS_TX);
    INFO(gps_msg.c_str());

    bool gps_found = false;

    // Try u-blox at 38400 baud FIRST (T-Deck Plus default)
    // This avoids sending L76K commands that could confuse u-blox
    GPSSerial.begin(38400, SERIAL_8N1, Pin::GPS_RX, Pin::GPS_TX);
    GPSSerial.setTimeout(500);
    delay(500);  // Give GPS time to start up

    uint32_t timeout = millis() + 1000;
    while (!GPSSerial.available() && millis() < timeout) {
        delay(10);
    }

    if (GPSSerial.available()) {
        INFO("  u-blox GPS detected at 38400 baud");
        gps_found = true;
    } else {
        // Try L76K at 9600 baud
        INFO("  No data at 38400, trying L76K at 9600...");
        GPSSerial.end();
        GPSSerial.begin(9600, SERIAL_8N1, Pin::GPS_RX, Pin::GPS_TX);
        GPSSerial.setTimeout(500);
        delay(200);

        if (try_l76k_init()) {
            // L76K initialization commands
            GPSSerial.write("$PCAS04,5*1C\r\n");    // GPS + GLONASS mode
            delay(100);
            GPSSerial.write("$PCAS03,1,1,1,1,1,1,1,1,1,1,,,0,0*02\r\n");  // Enable all NMEA
            delay(100);
            GPSSerial.write("$PCAS11,3*1E\r\n");    // Vehicle mode
            delay(100);
            gps_found = true;
            INFO("  L76K GPS initialized (GPS+GLONASS, Vehicle mode)");
        } else {
            // Last try: check for any GPS at 9600
            timeout = millis() + 1000;
            while (!GPSSerial.available() && millis() < timeout) {
                delay(10);
            }
            if (GPSSerial.available()) {
                INFO("  GPS detected at 9600 baud");
                gps_found = true;
            }
        }
    }

    // Drain buffer
    while (GPSSerial.available()) {
        GPSSerial.read();
    }

    if (!gps_found) {
        WARNING("  No GPS module detected!");
    }
}

void load_app_settings() {
    INFO("Loading application settings from NVS...");

    Preferences prefs;
    prefs.begin("settings", true);  // Read-only

    // Network
    app_settings.wifi_ssid = prefs.getString("wifi_ssid", "");
    app_settings.wifi_password = prefs.getString("wifi_pass", "");
    app_settings.tcp_host = prefs.getString("tcp_host", "sideband.connect.reticulum.network");
    app_settings.tcp_port = prefs.getUShort("tcp_port", 4965);

#ifdef PYXIS_TEST_HOOKS
    // Test mode: hard-override the TCP server so the harness on the Mac
    // can reach this T-Deck regardless of what's persisted in NVS. The
    // harness runs an rnsd with TCPServerInterface on the configured
    // address; pyxis dials it as a TCP CLIENT.
    //
    // Host:port come from env vars at build time (PYXIS_TEST_TCP_HOST,
    // PYXIS_TEST_TCP_PORT — see platformio.ini + .env.example). If
    // unset, the macros expand to empty/zero; fall back to NVS so a
    // missing env var doesn't silently brick test mode.
    {
        const char* test_host = PYXIS_TEST_TCP_HOST;
        if (test_host && test_host[0] != '\0') {
            app_settings.tcp_host = String(test_host);
        }
        const char* test_port_str = PYXIS_TEST_TCP_PORT;
        if (test_port_str && test_port_str[0] != '\0') {
            int test_port = atoi(test_port_str);
            if (test_port > 0) app_settings.tcp_port = test_port;
        }
    }
#endif

    // Identity
    app_settings.display_name = prefs.getString("disp_name", "");

    // Display
    app_settings.brightness = prefs.getUChar("brightness", 180);
    app_settings.keyboard_light = prefs.getBool("kb_light", false);
    app_settings.screen_timeout = prefs.getUShort("timeout", 60);
    app_settings.image_loading = prefs.getUChar("img_load", 2);  // default auto

    // Notifications
    app_settings.notification_sound = prefs.getBool("notif_snd", true);
    app_settings.notification_volume = prefs.getUChar("notif_vol", 10);

    // Interfaces
    app_settings.tcp_enabled = prefs.getBool("tcp_en", true);
#ifdef PYXIS_TEST_HOOKS
    // The test transport must be enabled after reading NVS; setting this beside
    // the earlier host/port override would be overwritten by tcp_en above.
    app_settings.tcp_enabled = true;
#endif
    app_settings.lora_enabled = prefs.getBool("lora_en", false);
    app_settings.lora_frequency = prefs.getFloat("lora_freq", 927.25f);
    app_settings.lora_bandwidth = prefs.getFloat("lora_bw", 50.0f);
    app_settings.lora_sf = prefs.getUChar("lora_sf", 7);
    app_settings.lora_cr = prefs.getUChar("lora_cr", 5);
    app_settings.lora_power = prefs.getChar("lora_pwr", 17);
    app_settings.auto_enabled = prefs.getBool("auto_en", false);
    app_settings.ble_enabled = prefs.getBool("ble_en", false);

    // Advanced
    app_settings.announce_interval = prefs.getULong("announce", 14400);
    app_settings.sync_interval = prefs.getULong("sync_int", 14400);  // Default 14400s = 4 hours
    app_settings.gps_time_sync = prefs.getBool("gps_sync", true);
    app_settings.transport_enabled = prefs.getBool("transport", false);

    // Propagation
    app_settings.prop_auto_select = prefs.getBool("prop_auto", true);
    app_settings.prop_selected_node = prefs.getString("prop_node", "");
    app_settings.prop_fallback_enabled = prefs.getBool("prop_fall", true);

    prefs.end();

    // Log loaded settings (hide password)
    String msg = "  WiFi SSID: " + (app_settings.wifi_ssid.length() > 0 ? app_settings.wifi_ssid : "(not set)");
    INFO(msg.c_str());
    msg = "  TCP Server: " + app_settings.tcp_host + ":" + String(app_settings.tcp_port);
    INFO(msg.c_str());
    msg = "  Brightness: " + String(app_settings.brightness);
    INFO(msg.c_str());
}

void setup_wifi() {
    // Check if WiFi credentials are configured
    if (app_settings.wifi_ssid.length() == 0) {
        WARNING("WiFi not configured - skipping WiFi setup");
        return;
    }

    String msg = "Connecting to WiFi: " + app_settings.wifi_ssid;
    INFO(msg.c_str());

    WiFi.mode(WIFI_STA);
    // Reconnect automatically if the AP drops the association — without this the
    // device stays offline until a reboot or a manual Settings -> Reconnect.
    WiFi.setAutoReconnect(true);
    // Don't persist creds to NVS on every begin(): the backstop re-issues begin()
    // periodically while down, and the app already persists creds in Preferences,
    // so NVS writes here would be redundant flash wear. setAutoReconnect is in-RAM
    // and unaffected.
    WiFi.persistent(false);
    WiFi.begin(app_settings.wifi_ssid.c_str(), app_settings.wifi_password.c_str());

    // Don't block boot waiting for WiFi association — the main loop
    // already sets up TCP and does NTP sync once WL_CONNECTED is
    // observed (search for `last_wifi_connected`). Give association
    // ~1s in case it lands fast (so we can do NTP+TCP synchronously
    // when possible), then continue.
    BOOT_PROFILE_WAIT_START("wifi_connect");
    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 1000) {
        delay(50);
        Serial.print(".");
    }
    Serial.println();
    BOOT_PROFILE_WAIT_END("wifi_connect");

    if (WiFi.status() == WL_CONNECTED) {
        INFO("WiFi associated during boot; post-connect services deferred until runtime initialization completes");
    } else {
        INFO("WiFi association deferred — main-loop event handler will "
             "do NTP/OTA setup when the connect lands");
    }
}

// One-shot post-WiFi-connect setup. Runs the first time WL_CONNECTED is
// observed — either at boot (via setup_wifi) or after async association
// completes (via the periodic-status-check branch in loop()). Pulls
// NTP, OTA, and UDP logging out of setup_wifi so the boot fast-path
// (no synchronous WiFi wait) doesn't lose them.
//
// NTP sync is kicked off here (configTzTime is non-blocking on ESP32 —
// it just stores the server list and starts the SNTP task) but the
// "did it land?" polling happens incrementally in pump_ntp_sync_if_pending()
// from loop(). The earlier in-place `getLocalTime` retry loop blocked
// loopTask for up to 10 s on first WiFi-associate, stalling RNS packet
// ingestion / LXMF delivery / SX1262 RX FIFO drain — a real one-shot
// dead zone for radio traffic. Splitting kick-off from polling fixes that.
static bool _wifi_post_connect_done = false;
static bool _ntp_pending = false;
static uint32_t _ntp_start_ms = 0;
static const uint32_t NTP_TIMEOUT_MS = 10000;  // matches former retry budget

void on_wifi_connected() {
    if (_wifi_post_connect_done) return;
    _wifi_post_connect_done = true;

    INFO("WiFi connected!");
    String msg = "  IP address: " + WiFi.localIP().toString();
    INFO(msg.c_str());
    msg = "  RSSI: " + String(WiFi.RSSI()) + " dBm";
    INFO(msg.c_str());

    // Try GPS time sync first (if GPS is initialized and we haven't synced already)
    if (!gps_time_synced) {
        // Fallback to NTP if GPS didn't work
        INFO("Syncing time via NTP (GPS not available)...");

        // Use configTzTime for proper timezone handling on ESP32
        // Eastern Time: EST5EDT = UTC-5, DST starts 2nd Sunday March, ends 1st Sunday Nov
        // This call is non-blocking — ESP32's lwIP SNTP task does the
        // actual network exchange. Polling for completion happens in
        // pump_ntp_sync_if_pending() (called from loop()).
        configTzTime("EST5EDT,M3.2.0,M11.1.0", "pool.ntp.org", "time.nist.gov");
        _ntp_pending = true;
        _ntp_start_ms = millis();
    } else {
        INFO("Time already synced via GPS");
    }

    {
        // NOTE: do NOT call WiFi.setSleep(false) here. The ESP32 REQUIRES WiFi
        // modem-sleep ENABLED whenever WiFi + Bluetooth coexist (shared 2.4GHz
        // radio); disabling it aborts at runtime ("Should enable WiFi modem sleep
        // when both WiFi and Bluetooth are enabled"). For OTA RF headroom, stop BLE
        // asynchronously from loop() after Update begins instead.

        // Initialize ArduinoOTA for wireless flashing
        static const char* OTA_HOSTNAME = "pyxis-tdeck";
        ArduinoOTA.setHostname(OTA_HOSTNAME);
        ArduinoOTA.onStart([]() {
            // MUST be non-blocking. ArduinoOTA calls onStart BEFORE it connects back
            // to the host, so anything slow here delays the connect-back past espota's
            // ~10s accept window and the transfer never starts ("No response from
            // device"). The old code called TCPClientInterface::stop() here, which
            // blocks up to 30s draining an in-flight connect -- that was the bug (and
            // its un-fed WDT also tripped reboots). Just log + feed the WDT; BLE/TCP
            // stay up during the transfer (some RF contention, but it completes). If
            // the transfer proves flaky, tear them down asynchronously from loop()
            // after Update has begun, never synchronously in this callback.
            INFO("OTA: Update starting");
            esp_task_wdt_reset();
        });
        ArduinoOTA.onEnd([]() { INFO("OTA: Update complete, rebooting"); });
        ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
            // Tight OTA service loop: feed WDT and yield to OTA networking
            // without returning to the heavy main loop
            esp_task_wdt_reset();
            static unsigned int last_pct = 999;
            unsigned int pct = progress * 100 / total;
            if (pct != last_pct && pct % 10 == 0) {
                last_pct = pct;
                Serial.printf("OTA: %u%%\n", pct);
            }
        });
        ArduinoOTA.onError([](ota_error_t error) { ERROR("OTA: Error"); });
        ArduinoOTA.begin();
        // ArduinoOTA.begin() returns void, so this is "started", not a verified-ready
        // state -- log the target instead of claiming readiness we can't confirm.
        INFO((String("OTA: wireless flash service started (") + OTA_HOSTNAME + ":3232)").c_str());

        // UDP log broadcasting is a diagnostic transport. Keeping it out of
        // production avoids network calls from the synchronous logger path.
#ifdef PYXIS_TEST_HOOKS
        udp_log_init();
        udp_log_ready = true;
        // Renamed upstream (microReticulum @ 0.3.0): setLogCallback -> set_log_callback.
        RNS::set_log_callback([](const char* msg, RNS::LogLevel level) {
            // Suppress noisy per-packet LoRa/transport trace lines on UDP
            // (still send to Serial for wired debugging)
            bool suppress_udp = false;
            if (level <= RNS::LOG_DEBUG) {
                // Quick prefix checks for the noisiest log sources
                if (strncmp(msg, "SX1262", 6) == 0 ||
                    strncmp(msg, "Transport::inbound", 18) == 0 ||
                    strncmp(msg, "AutoInterface:", 14) == 0 ||
                    strncmp(msg, "Packet::", 8) == 0 ||
                    strncmp(msg, "Creating packet", 15) == 0 ||
                    strncmp(msg, "Checking to see", 15) == 0 ||
                    strncmp(msg, "Caching packet", 14) == 0 ||
                    strncmp(msg, "Adding destination", 18) == 0 ||
                    strncmp(msg, "InterfaceImpl", 13) == 0 ||
                    strncmp(msg, "Identity::", 10) == 0 ||
                    strncmp(msg, "Dropped", 7) == 0) {
                    suppress_udp = true;
                }
            }
            // Serial (preserve wired debugging)
            Serial.print(RNS::getTimeString());
            Serial.print(" [");
            Serial.print(RNS::getLevelName(level));
            Serial.print("] ");
            Serial.println(msg);
            Serial.flush();
            // UDP broadcast (filtered)
            if (udp_log_ready && !suppress_udp) {
                char buf[512];
                int len = snprintf(buf, sizeof(buf), "%s [%s] %s",
                    RNS::getTimeString(), RNS::getLevelName(level), msg);
                if (len > 0) {
                    udp_send(buf, (size_t)len);
                }
            }
        });
        INFO("UDP log broadcasting on port 9999");
#endif
        if (g_boot_reset_reason != ESP_RST_POWERON || g_boot_lxst_step > 0 ||
                g_audio_phase_magic == AUDIO_PHASE_MAGIC) {
            const char* stack_label = g_boot_lxst_stack_legacy ? "stack_legacy_4x" : "stack_bytes";
            WARNINGF("BOOT CRASH EVIDENCE: reset=%d lxst_step=%u heap=%u %s=%u audio_phase=%u",
                     (int)g_boot_reset_reason, (unsigned)g_boot_lxst_step,
                     (unsigned)g_boot_lxst_heap, stack_label, (unsigned)g_boot_lxst_stack,
                     g_audio_phase_magic == AUDIO_PHASE_MAGIC ? (unsigned)g_audio_phase : 0U);
            g_audio_phase_magic = 0;
        }
    }
}

// Incremental NTP-completion poller. Called once per loop() pass. Single
// non-blocking getLocalTime probe (ms=0 → tries once, returns immediately).
// When the SNTP task lands the time, snapshots it into
// RNS::Utilities::OS::setTimeOffset so microReticulum sees real wall-clock.
// Bounded by NTP_TIMEOUT_MS — after that we log + give up, matching the
// 10 s budget of the previous synchronous retry loop.
static void pump_ntp_sync_if_pending() {
    if (!_ntp_pending) return;

    struct tm timeinfo;
    if (getLocalTime(&timeinfo, 0)) {
        // Set the time offset for Utilities::OS::time(). Use the 64-bit rolling
        // uptime OS::time() uses, not raw 32-bit millis() — see the GPS path for
        // why (a high32 != 0 would otherwise skew OS::time() by 49.7-day units).
        time_t now = time(nullptr);
        uint64_t uptime_ms = RNS::Utilities::OS::ltime() - RNS::Utilities::OS::getTimeOffset();
        uint64_t unix_ms = (uint64_t)now * 1000;
        RNS::Utilities::OS::setTimeOffset(unix_ms - uptime_ms);

        char time_str[64];
        strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S %Z", &timeinfo);
        String msg = "  NTP time synced: " + String(time_str);
        INFO(msg.c_str());
        {
            char tbuf[96];
            snprintf(tbuf, sizeof(tbuf), "  NTP time offset set: OS::time()=%lu (unix=%lu)",
                     (unsigned long)RNS::Utilities::OS::time(), (unsigned long)now);
            INFO(tbuf);
        }
        _ntp_pending = false;
        return;
    }

    if (millis() - _ntp_start_ms >= NTP_TIMEOUT_MS) {
        WARNING("NTP time sync failed!");
        _ntp_pending = false;
    }
}

static constexpr const char* LITTLEFS_PARTITION_LABEL = "spiffs";

void setup_hardware() {
    INFO("\n=== Hardware Initialization ===");

    // Initialize LittleFS for persistence.
    //
    // Pre-graft: pyxis used its own RNS::FileSystem(new UniversalFileSystem())
    // wrapper. Vanilla upstream microReticulum @ 0.3.0 deleted RNS::FileSystem
    // entirely and replaced it with microStore (an out-of-tree dep). microStore
    // ships filesystem adapters activated by build flags. We use LittleFS
    // (-DUSTORE_USE_LITTLEFS) because it tolerates sustained writes much
    // better than SPIFFS — the path table backend (microStore::BasicFileStore)
    // does several puts/sec under network load, and SPIFFS's GC stalls
    // were causing flush failures.
    //
    // Pyxis's lib/universal_filesystem/ is now dead code on this build path and
    // can be deleted once the graft lands.
    static microStore::Adapters::LittleFSFileSystem fs("/littlefs");

    // Mount non-destructively first: never format on a mount failure by itself,
    // because a corrupt filesystem holds user conversations that must be preserved.
    //
    // An erased or uninitialized LittleFS partition is all 0xFF. Its mount fails,
    // but formatting is safe because the partition contains no programmed bytes.
    // Any nonblank or unreadable partition remains untouched and falls through to
    // recovery mode. The policy is portable so every destructive branch is covered
    // by host tests while these callbacks retain the real ESP32 operations.
    const esp_partition_t* littlefs_partition = nullptr;
    persistent_storage_ready = Storage::mount_or_initialize_erased_littlefs(
        []() { return fs.init(false); },
        [&littlefs_partition](size_t& size) {
            littlefs_partition = esp_partition_find_first(
                ESP_PARTITION_TYPE_DATA,
                ESP_PARTITION_SUBTYPE_DATA_SPIFFS,
                LITTLEFS_PARTITION_LABEL);
            if (!littlefs_partition) {
                ERROR("Unable to locate LittleFS partition for blank check");
                return false;
            }
            size = littlefs_partition->size;
            return true;
        },
        [&littlefs_partition](size_t offset, uint8_t* buffer, size_t size) {
            if (esp_partition_read(littlefs_partition, offset, buffer, size) != ESP_OK) {
                ERROR("Failed to read LittleFS partition for blank check");
                return false;
            }
            return true;
        },
        []() {
            // Use LittleFS.begin() directly because microStore's adapter returns
            // immediately when its non-destructive mount fails.
            INFO("Blank LittleFS partition; formatting once");
            return LittleFS.begin(
                true, "/littlefs", 10, LITTLEFS_PARTITION_LABEL);
        });
    location_filesystem_available = persistent_storage_ready;
    if (!persistent_storage_ready) {
        ERROR("FileSystem mount failed; preserving persistent data");
    } else {
        INFO("FileSystem mounted");
        RNS::Utilities::OS::register_filesystem(fs);
        INFO("Filesystem registered");
#ifdef BOOT_PROFILING_ENABLED
        RNS::Instrumentation::BootProfiler::setFilesystemReady(true);
#endif
    }

    // Initialize I2C for keyboard and touch
    Wire.begin(Pin::I2C_SDA, Pin::I2C_SCL);
    Wire.setClock(I2C::FREQUENCY);
    INFO("I2C initialized");

    // Note: POWER_EN already set HIGH in setup() before display splash
    INFO("Power enabled (early init)");
}

void confirm_running_firmware() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (!running) {
        ERROR("Unable to identify running OTA partition");
        return;
    }

    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    esp_err_t state_result = esp_ota_get_state_partition(running, &state);
    INFOF("Running firmware: version=%s partition=%s subtype=%d address=0x%lx state=%d",
          FIRMWARE_VERSION, running->label, static_cast<int>(running->subtype),
          static_cast<unsigned long>(running->address), static_cast<int>(state));

    if (state_result == ESP_OK &&
        (state == ESP_OTA_IMG_NEW || state == ESP_OTA_IMG_PENDING_VERIFY)) {
        esp_err_t result = esp_ota_mark_app_valid_cancel_rollback();
        if (result == ESP_OK) {
            INFO("Running firmware marked valid; OTA rollback cancelled");
        } else {
            ERRORF("Failed to mark running firmware valid: %s", esp_err_to_name(result));
        }
    }
}

void setup_lvgl_and_ui() {
    INFO("\n=== LVGL & UI Initialization ===");

    // Initialize LVGL with all hardware drivers
    if (!UI::LVGL::LVGLInit::init()) {
        ERROR("LVGL initialization failed!");
        while (1) delay(1000);
    }

    // Match LVGL default screen background to splash color (#1D1A1E)
    // so LVGL's first render doesn't flash over the boot splash
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x1D1A1E), 0);
    lv_obj_set_style_bg_opa(lv_scr_act(), LV_OPA_COVER, 0);

    INFO("LVGL initialized");
    INFO("LVGL task start deferred until UI manager is ready "
         "(splash stays visible until first real frame)");

    // Initialize memory monitoring (if enabled)
#ifdef MEMORY_INSTRUMENTATION_ENABLED
    INFO("Initializing memory monitor...");
    if (RNS::Instrumentation::MemoryMonitor::init(30000)) {
        INFO("Memory monitor started (30s interval)");

        // Register LVGL task for stack monitoring
        TaskHandle_t lvgl_task = UI::LVGL::LVGLInit::get_task_handle();
        if (lvgl_task != nullptr) {
            RNS::Instrumentation::MemoryMonitor::registerTask(lvgl_task, "lvgl");
            INFO("  Registered LVGL task");
        }
    } else {
        WARNING("Failed to start memory monitor");
    }
#endif
}

void enter_storage_recovery_mode() {
    storage_recovery_mode = true;
    ERROR("Persistent storage unavailable; entering non-destructive recovery mode");

    lv_obj_clean(lv_scr_act());
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x1D1A1E), 0);

    lv_obj_t* title = lv_label_create(lv_scr_act());
    lv_label_set_text(title, "Persistent storage unavailable");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFF6B6B), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 48);

    lv_obj_t* detail = lv_label_create(lv_scr_act());
    lv_obj_set_width(detail, 280);
    lv_label_set_long_mode(detail, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(detail, lv_color_hex(0xF0F0F0), 0);
    lv_label_set_text(detail,
        "LittleFS could not be mounted.\n\n"
        "Persistent data was not erased.\n"
        "Messaging is disabled to prevent further damage.\n\n"
        "USB serial recovery remains available.");
    lv_obj_align(detail, LV_ALIGN_CENTER, 0, 18);

    if (!UI::LVGL::LVGLInit::start_task(1, 1)) {
        ERROR("Failed to start LVGL recovery task");
        while (1) delay(1000);
    }
    INFO("Storage recovery UI active");
}

static void configure_loop_watchdog() {
    // The 60-second panic policy is installed at the start of setup(), before
    // any application worker can subscribe to Arduino's shorter default TWDT.
    // Subscribe loopTask here after startup has completed. Recovery mode uses
    // this same path before starting its LVGL worker.
    esp_err_t loop_wdt_status = esp_task_wdt_status(nullptr);
    if (loop_wdt_status == ESP_ERR_NOT_FOUND) {
        ESP_ERROR_CHECK(esp_task_wdt_add(nullptr));
    } else {
        ESP_ERROR_CHECK(loop_wdt_status);
    }
    RNS::Utilities::OS::set_loop_callback([]() { esp_task_wdt_reset(); });
    INFO("Task Watchdog: loopTask subscribed (60s timeout, panic enabled)");
}

void setup_reticulum() {
    INFO("\n=== Reticulum Initialization ===");

    // Create Reticulum instance (no auto-init)
    reticulum = new Reticulum();

    // Transport mode makes this handheld route traffic for other nodes across
    // every enabled interface. Keep it off unless the user explicitly accepts
    // the warning in Settings. Endpoint path persistence does not require it.
    Reticulum::transport_enabled(app_settings.transport_enabled);
    if (app_settings.transport_enabled) {
        WARNING("Reticulum transport mode ENABLED: this device will relay traffic for other nodes");
    } else {
        INFO("Reticulum transport mode disabled (endpoint-only)");
    }

    // Reduce transport log verbosity — LOG_TRACE floods serial with
    // token/link/announce details that drown out audio diagnostics.
    RNS::loglevel(RNS::LOG_INFO);

    // Load or create identity using NVS (Non-Volatile Storage)
    // NVS is preserved across flashes unlike SPIFFS
    Preferences prefs;
    prefs.begin("reticulum", false);  // namespace "reticulum", read-write

    size_t key_len = prefs.getBytesLength("identity");
    INFO("Checking for identity in NVS...");
    Serial.printf("NVS identity key length: %u\n", key_len);

    if (key_len == 64) {  // Private key is 64 bytes
        INFO("Identity found in NVS, loading...");
        uint8_t key_data[64];
        prefs.getBytes("identity", key_data, 64);
        Bytes private_key(key_data, 64);
        identity = new Identity(false);  // Create without generating keys
        if (identity->load_private_key(private_key)) {
            INFO("  Identity loaded successfully from NVS");
        } else {
            ERROR("  Failed to load identity from NVS, creating new");
            identity = new Identity();
            Bytes priv_key = identity->get_private_key();
            prefs.putBytes("identity", priv_key.data(), priv_key.size());
            INFO("  New identity saved to NVS");
        }
    } else {
        INFO("No identity in NVS, creating new identity");
        identity = new Identity();
        Bytes priv_key = identity->get_private_key();
        size_t written = prefs.putBytes("identity", priv_key.data(), priv_key.size());
        Serial.printf("  Wrote %u bytes to NVS\n", written);
        INFO("  Identity saved to NVS");
    }
    prefs.end();

    std::string identity_hex = identity->get_public_key().toHex().substr(0, 16);
    std::string msg = "  Identity: " + identity_hex + "...";
    INFO(msg.c_str());

    // Add TCP client interface (if enabled and WiFi connected)
    start_tcp_interface();
    if (!tcp_interface_impl && app_settings.tcp_enabled) {
        INFO("WiFi not connected yet - TCP will start when WiFi connects");
    }

    // Add LoRa interface (if enabled)
    if (app_settings.lora_enabled) {
        INFO("Initializing LoRa interface...");

        lora_interface_impl = new SX1262Interface("LoRa");

        // Apply configuration from settings
        SX1262Config lora_config;
        lora_config.frequency = app_settings.lora_frequency;
        lora_config.bandwidth = app_settings.lora_bandwidth;
        lora_config.spreading_factor = app_settings.lora_sf;
        lora_config.coding_rate = app_settings.lora_cr;
        lora_config.tx_power = app_settings.lora_power;
        lora_interface_impl->set_config(lora_config);

        lora_interface = new Interface(lora_interface_impl);

        if (!lora_interface->start()) {
            ERROR("Failed to initialize LoRa interface!");
        } else {
            INFO("LoRa interface started");
            Transport::register_interface(*lora_interface);
        }
    } else {
        INFO("LoRa interface disabled in settings");
    }

    // Add Auto interface (if enabled). Use the idempotent helper so
    // on_wifi_connected can re-attempt if WiFi associates after this
    // boot block runs (it usually does — wifi_connect typically
    // takes 2-5s, well past where we are in boot).
    if (app_settings.auto_enabled) {
        if (WiFi.status() == WL_CONNECTED) {
            start_auto_interface();
        } else {
            WARNING("AutoInterface enabled but WiFi not connected - "
                    "will retry from on_wifi_connected");
        }
    } else {
        INFO("AutoInterface disabled in settings");
    }

    // Add BLE Mesh interface (if enabled)
    // Uses NimBLE stack by default (env:tdeck), Bluedroid available via env:tdeck-bluedroid
    // NimBLE uses ~100KB less internal RAM than Bluedroid
    if (app_settings.ble_enabled) {
        INFO("Initializing BLE Mesh interface...");

        // Allocate BLEInterface in PSRAM to save ~22KB internal heap
        // Use calloc to zero-initialize — prevents stale PSRAM data from appearing as valid
        void* ble_mem = heap_caps_calloc(1, sizeof(BLEInterface), MALLOC_CAP_SPIRAM);
        ble_interface_impl = new (ble_mem) BLEInterface("BLE");
        // Testing: DUAL mode with WiFi radio completely disabled
        ble_interface_impl->setRole(RNS::BLE::Role::DUAL);
        ble_interface_impl->setLocalIdentity(identity->get_public_key().left(16));
        // Set device name to TD-XXXXXX format (last 6 hex chars of identity) for T-Deck
        std::string ble_name = "TD-" + identity->get_public_key().toHex().substr(26, 6);
        ble_interface_impl->setDeviceName(ble_name);
        ble_interface = new Interface(ble_interface_impl);

        if (!ble_interface->start()) {
            ERROR("Failed to initialize BLE interface!");
        } else {
            INFO("BLE Mesh interface started");
            Transport::register_interface(*ble_interface);

            // Start BLE on its own FreeRTOS task (core 0, priority 1)
            // This prevents BLE operations from blocking the main loop
            if (ble_interface_impl->start_task(1, 0)) {
                INFO("BLE task started on core 0");
            } else {
                WARNING("Failed to start BLE task, will run in main loop");
            }
        }
    } else {
        INFO("BLE Mesh interface disabled in settings");
    }

    // Start Transport (initializes Transport identity and enables packet processing)
    reticulum->start();
}

void setup_lxmf() {
    INFO("\n=== LXMF Initialization ===");

    // Create message store
    message_store = new MessageStore("/lxmf");
    INFO("Message store ready");

    // Wire up the SD card as the archive tier so messages older than
    // HOT_MESSAGES_PER_CONVERSATION (50) get moved off LittleFS. This
    // is critical for sustained operation: the LittleFS partition is
    // 1.875MB and a sustained-receive soak fills it in ~30min. With
    // SD archive enabled, hot stays bounded indefinitely.
    if (Hardware::TDeck::SDAccess::is_ready()) {
        // Path on the SD card. We use "/lxmf-archive" (rather than the
        // hot path "/lxmf") so the archive is clearly distinct from
        // anything else the SD card might hold.
        static Hardware::TDeck::SDArchiveFileSystem sd_archive_fs;
        message_store->set_archive_filesystem(sd_archive_fs, "/lxmf-archive");
        INFO("Message store: SD archive enabled at /lxmf-archive");
    } else {
        WARNING("Message store: SD card not ready, archive disabled — "
                "older messages will be deleted instead of archived");
    }

    // Create LXMF router
    router = new LXMRouter(*identity, "/lxmf");
    INFO("LXMF router created");

    // Create and register propagation node manager
    propagation_manager = new PropagationNodeManager();
    Transport::register_announce_handler(HAnnounceHandler(propagation_manager));
    INFO("Propagation node manager registered");

    // Configure propagation settings
    router->set_fallback_to_propagation(app_settings.prop_fallback_enabled);
    router->set_propagation_only(app_settings.prop_only);
    if (!app_settings.prop_selected_node.isEmpty()) {
        // Use stored node (works for both manual and auto-select as initial/fallback)
        Bytes selected_node;
        selected_node.assignHex(app_settings.prop_selected_node.c_str());
        router->set_outbound_propagation_node(selected_node);
        if (app_settings.prop_auto_select) {
            INFO(("  Propagation node: auto-select (using last known: " + app_settings.prop_selected_node.substring(0, 16) + "...)").c_str());
        } else {
            INFO(("  Selected propagation node: " + app_settings.prop_selected_node.substring(0, 16) + "...").c_str());
        }
    } else {
        INFO("  Propagation node: auto-select (no cached node)");
    }
    INFO(("  Fallback to propagation: " + String(app_settings.prop_fallback_enabled ? "enabled" : "disabled")).c_str());
    INFO(("  Propagation only: " + String(app_settings.prop_only ? "enabled" : "disabled")).c_str());

    // Set display name from settings for announces
    if (!app_settings.display_name.isEmpty()) {
        router->set_display_name(app_settings.display_name.c_str());
    }

    // Only do network stuff if TCP interface exists
    if (tcp_interface) {
        // Wait for TCP connection to stabilize before announcing
        INFO("Waiting 3 seconds for TCP connection to stabilize...");
        BOOT_PROFILE_WAIT_START("tcp_stabilize");
        delay(3000);
        BOOT_PROFILE_WAIT_END("tcp_stabilize");

        // Record whether TCP stabilized during boot. Destination announces are
        // deferred until UIManager has constructed lxst.telephony.
        if (tcp_interface->online()) {
            INFO("TCP interface online: YES");
        } else {
            INFO("TCP interface online: NO");
        }
    } else {
        WARNING("No TCP interface - network features disabled until WiFi configured");
    }

    std::string dest_hash = router->delivery_destination().hash().toHex();
    std::string msg = "  Delivery destination: " + dest_hash;
    INFO(msg.c_str());
}

void update_radio_activity_source() {
    if (!ui_manager) return;

    UI::LXMF::RadioActivityScreen::RadioConfig display_config;
    if (lora_interface_impl) {
        const SX1262Config& config = lora_interface_impl->get_config();
        display_config.frequency_mhz = config.frequency;
        display_config.bandwidth_khz = config.bandwidth;
        display_config.spreading_factor = config.spreading_factor;
        display_config.coding_rate = config.coding_rate;
        display_config.tx_power_dbm = config.tx_power;
        display_config.available = lora_interface && lora_interface->online();
    }
    ui_manager->set_radio_activity_source(
        []() {
            return lora_interface_impl
                ? lora_interface_impl->radio_activity_snapshot()
                : RadioActivity::Snapshot{};
        },
        display_config);
}

void setup_ui_manager() {
    INFO("\n=== UI Manager Initialization ===");

    // Create UI manager
    ui_manager = new UI::LXMF::UIManager(*reticulum, *router, *message_store, location_filesystem_available);

    if (!ui_manager->init()) {
        ERROR("UI manager initialization failed!");
        while (1) delay(1000);
    }
    update_radio_activity_source();

    // Set initial RNS connection status (check all interfaces)
    {
        bool tcp_online = tcp_interface && tcp_interface->online();
        bool lora_online = lora_interface && lora_interface->online();
        last_tcp_online = tcp_online;
        last_lora_online = lora_online;

        String status_str;
        if (tcp_online && lora_online) {
            status_str = "TCP+LoRa";
        } else if (tcp_online) {
            status_str = "TCP: " + app_settings.tcp_host;
        } else if (lora_online) {
            status_str = "LoRa";
        }
        ui_manager->set_rns_status(tcp_online || lora_online, status_str);
    }

    // Set propagation node manager
    if (propagation_manager) {
        ui_manager->set_propagation_node_manager(propagation_manager);
    }

    // Set LoRa interface for RSSI display
    if (lora_interface) {
        ui_manager->set_lora_interface(lora_interface);
    }

    // Set BLE interface for connection count display
    if (ble_interface) {
        ui_manager->set_ble_interface(ble_interface);
    }

    // Set GPS for satellite count display
    ui_manager->set_gps(&gps);

    // Publish the exact running build (with OTA slot) to the Status screen
    if (ui_manager->get_status_screen()) {
        String firmware_info = FIRMWARE_VERSION;
        const esp_partition_t* running_partition = esp_ota_get_running_partition();
        if (running_partition) {
            firmware_info += " [";
            firmware_info += running_partition->label;
            firmware_info += "]";
        }
        ui_manager->get_status_screen()->set_firmware_version(firmware_info);
        ui_manager->get_status_screen()->set_gps(&gps);
    }

    // Configure settings screen
    UI::LXMF::SettingsScreen* settings = ui_manager->get_settings_screen();
    if (settings) {
        // Set brightness change callback (immediate)
        settings->set_brightness_change_callback([](uint8_t brightness) {
            // Apply brightness immediately via display backlight
            ledcWrite(0, brightness);  // Channel 0 is backlight on T-Deck
            INFO(("Brightness changed to " + String(brightness)).c_str());
        });

        // Set WiFi reconnect callback (deferred to main loop to avoid blocking LVGL task)
        settings->set_wifi_reconnect_callback([](const String& ssid, const String& password) {
            if (ssid.isEmpty()) {
                WARNING("WiFi reconnect skipped: SSID is empty");
                return;
            }
            pending_wifi_ssid = ssid;
            pending_wifi_password = password;
            wifi_reconnect_pending = true;
            INFO(("WiFi reconnect queued for: " + ssid).c_str());
        });

        // Set save callback (update app_settings and apply)
        settings->set_save_callback([](const UI::LXMF::AppSettings& new_settings) -> bool {
            UI::LXMF::RouterLock router_lock(0);
            if (!router_lock.acquired()) {
                WARNING("Router busy; settings application retained for retry");
                return false;
            }
            // Check what changed
            bool wifi_settings_changed = (new_settings.wifi_ssid != app_settings.wifi_ssid) ||
                                        (new_settings.wifi_password != app_settings.wifi_password);
            bool tcp_settings_changed = (new_settings.tcp_enabled != app_settings.tcp_enabled) ||
                                       (new_settings.tcp_host != app_settings.tcp_host) ||
                                       (new_settings.tcp_port != app_settings.tcp_port);
            bool lora_settings_changed = (new_settings.lora_enabled != app_settings.lora_enabled) ||
                                        (new_settings.lora_frequency != app_settings.lora_frequency) ||
                                        (new_settings.lora_bandwidth != app_settings.lora_bandwidth) ||
                                        (new_settings.lora_sf != app_settings.lora_sf) ||
                                        (new_settings.lora_cr != app_settings.lora_cr) ||
                                        (new_settings.lora_power != app_settings.lora_power);
            bool auto_settings_changed = (new_settings.auto_enabled != app_settings.auto_enabled);
            bool ble_settings_changed = (new_settings.ble_enabled != app_settings.ble_enabled);
            bool transport_settings_changed = (new_settings.transport_enabled != app_settings.transport_enabled);
            bool display_name_changed = (new_settings.display_name != app_settings.display_name);
            // Immediate: the next NomadNet page load reads the policy from
            // app_settings; no interface restart required.
            app_settings.image_loading = new_settings.image_loading;

            // Reconnect is serviced by the main loop's existing bounded,
            // watchdog-fed reconnect path after this settings application
            // releases the router lock.
            if (wifi_settings_changed && new_settings.wifi_ssid.length() > 0) {
                pending_wifi_ssid = new_settings.wifi_ssid;
                pending_wifi_password = new_settings.wifi_password;
                wifi_reconnect_pending = true;
                INFO(("WiFi reconnect queued for: " + new_settings.wifi_ssid).c_str());
            }
            app_settings.wifi_ssid = new_settings.wifi_ssid;
            app_settings.wifi_password = new_settings.wifi_password;

            // Update router display name while the callback's outer RouterLock is held.
            if (display_name_changed && router && !new_settings.display_name.isEmpty()) {
                router->set_display_name(new_settings.display_name.c_str());
            }
            app_settings.display_name = new_settings.display_name;

            // Handle TCP interface changes at runtime
            if (tcp_settings_changed) {
                if (tcp_interface_impl) {
                    INFO("Stopping TCP interface...");
                    tcp_interface_impl->stop();
                }

                if (new_settings.tcp_enabled) {
                    if (!tcp_interface_impl) {
                        create_tcp_interface();
                    }
                    tcp_interface_impl->set_target_host(new_settings.tcp_host.c_str());
                    tcp_interface_impl->set_target_port(new_settings.tcp_port);
                    // A failed initial connection is transient; TCPClientInterface
                    // owns its background retry state once configured.
                    if (!tcp_interface_impl->start()) {
                        ERROR("Failed to start TCP connect worker");
                        return false;
                    }
                    if (!tcp_interface_registered) {
                        Transport::register_interface(*tcp_interface);
                        tcp_interface_registered = true;
                    }
                } else {
                    INFO("TCP interface disabled");
                }
                app_settings.tcp_enabled = new_settings.tcp_enabled;
                app_settings.tcp_host = new_settings.tcp_host;
                app_settings.tcp_port = new_settings.tcp_port;
            }

            // Handle LoRa interface changes at runtime
            if (lora_settings_changed) {
                if (lora_interface_impl) {
                    INFO("Stopping LoRa interface...");
                    lora_interface_impl->stop();
                }

                if (new_settings.lora_enabled) {
                    INFO("Starting LoRa interface with new settings...");

                    // Create interface if it doesn't exist yet
                    if (!lora_interface_impl) {
                        INFO("Creating new LoRa interface...");
                        lora_interface_impl = new SX1262Interface("LoRa");
                        lora_interface = new Interface(lora_interface_impl);
                    }

                    SX1262Config lora_config;
                    lora_config.frequency = new_settings.lora_frequency;
                    lora_config.bandwidth = new_settings.lora_bandwidth;
                    lora_config.spreading_factor = new_settings.lora_sf;
                    lora_config.coding_rate = new_settings.lora_cr;
                    lora_config.tx_power = new_settings.lora_power;
                    lora_interface_impl->set_config(lora_config);

                    if (lora_interface->start()) {
                        INFO("LoRa interface started");
                        // Register with transport if not already registered
                        Transport::register_interface(*lora_interface);
                    } else {
                        ERROR("Failed to start LoRa interface!");
                        return false;
                    }
                } else {
                    INFO("LoRa interface disabled");
                }
                update_radio_activity_source();
                app_settings.lora_enabled = new_settings.lora_enabled;
                app_settings.lora_frequency = new_settings.lora_frequency;
                app_settings.lora_bandwidth = new_settings.lora_bandwidth;
                app_settings.lora_sf = new_settings.lora_sf;
                app_settings.lora_cr = new_settings.lora_cr;
                app_settings.lora_power = new_settings.lora_power;
            }

            // Handle Auto interface changes at runtime
            if (auto_settings_changed) {
                if (auto_interface_impl) {
                    INFO("Stopping AutoInterface...");
                    auto_interface_impl->stop();
                }

                if (new_settings.auto_enabled && WiFi.status() == WL_CONNECTED) {
                    INFO("Starting AutoInterface...");

                    // Create interface if it doesn't exist yet
                    if (!auto_interface_impl) {
                        INFO("Creating new AutoInterface...");
                        auto_interface_impl = new AutoInterface("Auto");
                        auto_interface = new Interface(auto_interface_impl);
                    }

                    if (auto_interface->start()) {
                        INFO("AutoInterface started");
                        // Register with transport if not already registered
                        Transport::register_interface(*auto_interface);
                    } else {
                        ERROR("Failed to start AutoInterface!");
                        return false;
                    }
                } else if (new_settings.auto_enabled) {
                    WARNING("AutoInterface enabled but WiFi not connected");
                } else {
                    INFO("AutoInterface disabled");
                }
                app_settings.auto_enabled = new_settings.auto_enabled;
            }

            // Handle BLE interface changes at runtime
            if (ble_settings_changed) {
                if (ble_interface_impl) {
                    INFO("Stopping BLE interface...");
                    ble_interface_impl->stop();
                }

                if (new_settings.ble_enabled) {
                    INFO("Starting BLE interface...");

                    // Create interface if it doesn't exist yet
                    if (!ble_interface_impl) {
                        INFO("Creating new BLE interface...");
                        void* ble_mem = heap_caps_calloc(1, sizeof(BLEInterface), MALLOC_CAP_SPIRAM);
                        if (!ble_mem) {
                            ERROR("Failed to allocate BLE interface in PSRAM");
                            return false;
                        }
                        ble_interface_impl = new (ble_mem) BLEInterface("BLE");
                        // Testing: DUAL mode with WiFi radio completely disabled
                        ble_interface_impl->setRole(RNS::BLE::Role::DUAL);
                        ble_interface_impl->setLocalIdentity(identity->get_public_key().left(16));
                        std::string ble_name = "TD-" + identity->get_public_key().toHex().substr(26, 6);
                        ble_interface_impl->setDeviceName(ble_name);
                        ble_interface = new Interface(ble_interface_impl);
                    }

                    if (ble_interface->start()) {
                        INFO("BLE interface started");
                        // Register with transport if not already registered
                        Transport::register_interface(*ble_interface);
                        // Runtime enable must use the same single, watched BLE
                        // owner as boot-time initialization. If the worker
                        // already survived a prior disable, start_task is a no-op.
                        if (ble_interface_impl->start_task(1, 0)) {
                            INFO("BLE task running on core 0");
                        } else {
                            ERROR("Failed to start BLE task; disabling BLE interface");
                            ble_interface_impl->stop();
                        }
                    } else {
                        ERROR("Failed to start BLE interface!");
                        return false;
                    }
                } else {
                    INFO("BLE interface disabled");
                }
                app_settings.ble_enabled = new_settings.ble_enabled;
            }

            // Commit the runtime snapshot only after every fallible transition
            // above has succeeded. A false return leaves comparisons intact so
            // SettingsScreen can retry the persisted desired snapshot.
            if (transport_settings_changed) {
                WARNING("Transport mode setting changed; reboot required before it takes effect");
            }
            app_settings = new_settings;

            // Apply propagation settings to router
            if (router) {
                router->set_fallback_to_propagation(new_settings.prop_fallback_enabled);
                router->set_propagation_only(new_settings.prop_only);

                // When auto-select is enabled, save the current effective node for next boot
                if (new_settings.prop_auto_select && propagation_manager) {
                    Bytes effective = propagation_manager->get_effective_node();
                    if (effective.size() > 0) {
                        app_settings.prop_selected_node = String(effective.toHex().c_str());
                        // Also persist to NVS
                        Preferences prefs;
                        prefs.begin("lxmf", false);
                        prefs.putString("prop_node", app_settings.prop_selected_node);
                        prefs.end();
                        INFO(("  Cached effective propagation node: " + app_settings.prop_selected_node.substring(0, 16) + "...").c_str());
                    }
                }
            }

            INFO("Settings saved");
            return true;
        });
    }

    // Apply initial brightness from settings
    ledcWrite(0, app_settings.brightness);

    INFO("UI manager ready");
}

// Create and start TCP interface, register with Transport.
// Safe to call multiple times - no-op if interface already exists.
// Idempotent AutoInterface starter. Call from both boot and the
// post-WiFi handler — the boot path fires before WiFi finishes
// associating, so the boot-time gate fails and AutoInterface
// silently never starts. Mirroring start_tcp_interface()'s pattern
// makes "UI shows AutoInterface enabled" actually take effect once
// WiFi lands a few seconds later.
void start_auto_interface() {
    if (!app_settings.auto_enabled || WiFi.status() != WL_CONNECTED) {
        return;
    }
    if (!auto_interface_impl) {
        INFO("Initializing AutoInterface (IPv6 peer discovery)...");
        auto_interface_impl = new AutoInterface("Auto");
        auto_interface = new Interface(auto_interface_impl);
        if (!auto_interface->start()) {
            ERROR("Failed to initialize AutoInterface!");
        } else {
            INFO("AutoInterface started");
            Transport::register_interface(*auto_interface);
        }
    } else if (!auto_interface->online()) {
        // Interface exists but stopped (post-disconnect): restart.
        INFO("Restarting AutoInterface (was stopped)...");
        if (auto_interface->start()) {
            INFO("AutoInterface restarted");
        } else {
            ERROR("AutoInterface restart failed!");
        }
    }
}

void create_tcp_interface() {
    if (tcp_interface_impl) return;
    tcp_interface_impl = new TCPClientInterface("tcp0");
    tcp_interface_impl->set_operation_active_callback([]() {
        return ui_manager && ui_manager->nomad_operation_active();
    });
    tcp_interface = new Interface(tcp_interface_impl);
}

void start_tcp_interface() {
    if (!app_settings.tcp_enabled || WiFi.status() != WL_CONNECTED) {
        return;
    }

    if (!tcp_interface_impl) {
        String server_addr = app_settings.tcp_host + ":" + String(app_settings.tcp_port);
        INFO(("Creating TCP interface to " + std::string(server_addr.c_str())).c_str());
        create_tcp_interface();
    }
    if (tcp_interface_registered) return;
    INFO("Starting TCP interface...");
    tcp_interface_impl->set_target_host(app_settings.tcp_host.c_str());
    tcp_interface_impl->set_target_port(app_settings.tcp_port);
    if (!tcp_interface_impl->start()) {
        ERROR("TCP connect worker start failed; retry remains armed");
        return;
    }
    Transport::register_interface(*tcp_interface);
    tcp_interface_registered = true;
}

void setup() {
    // Initialize serial
    Serial.begin(115200);
    delay(100);
    if (!UI::LXMF::RouterLock::initialize()) {
        ERROR("Failed to initialize router mutex");
        while (true) delay(1000);
    }

    // Apply the production TWDT policy before any application worker task is
    // created. Arduino-ESP32 starts with a baked 5s policy; BLE/LVGL workers
    // subscribe later and require the audited 60s window for bounded flash and
    // GATT operations. Task subscriptions are added at their creation sites.
    ESP_ERROR_CHECK(esp_task_wdt_init(60, true));

#ifdef PYXIS_TEST_HOOKS
    // Create diagnostic recorder synchronization before any audio task starts.
    g_rec_mutex = xSemaphoreCreateMutex();
    if (!g_rec_mutex) {
        ERROR("Failed to create recorder mutex; T:RECORD will be unavailable");
    }
#endif

    INFO("\n");
    INFO("╔══════════════════════════════════════╗");
    INFO("║   LXMF Messenger for T-Deck Plus    ║");
    INFO("║   Pyxis + LVGL UI                   ║");
    INFO("╚══════════════════════════════════════╝");
    INFO("");

    // Enable peripheral power rail before display init.
    // Display needs ~120ms after power-on before accepting SPI commands
    // (ST7789V power-on reset time). Without this delay, SWRESET is sent
    // to an unpowered chip and silently lost.
    pinMode(Pin::POWER_EN, OUTPUT);
    digitalWrite(Pin::POWER_EN, HIGH);
    delay(150);

    // Show boot splash ASAP — before any slow init (GPS, WiFi, SD, Reticulum).
    Hardware::TDeck::Display::init_hardware_only();

    // Capture ESP reset reason early (before WiFi) — logged after WiFi init for UDP visibility
    g_boot_reset_reason = esp_reset_reason();

    // Check for LXST crash breadcrumb from previous boot
    {
        Preferences _dbg;
        _dbg.begin("lxst_dbg", true);
        uint8_t step = _dbg.getUChar("step", 0);
        g_boot_lxst_step = step;
        if (step > 0) {
            uint32_t heap = _dbg.getUInt("heap", 0);
            const RNS::Instrumentation::StackTelemetryRecord stack_record =
                RNS::Instrumentation::readStackTelemetry(_dbg);
            g_boot_lxst_heap = heap;
            g_boot_lxst_stack = stack_record.bytes;
            g_boot_lxst_stack_legacy = stack_record.legacy_scaled;
            char buf[112];
            const char* stack_label = stack_record.legacy_scaled ? "stack_legacy_4x" : "stack_bytes";
            snprintf(buf, sizeof(buf), "LXST CRASH: last step=%u heap=%u %s=%u",
                     step, heap, stack_label, stack_record.bytes);
            WARNING(buf);
        }
        _dbg.end();
        // Clear breadcrumb
        Preferences _dbg2;
        _dbg2.begin("lxst_dbg", false);
        _dbg2.putUChar("step", 0);
        _dbg2.end();
    }

    // Initialize hardware
    BOOT_PROFILE_START("hardware");
    setup_hardware();
    BOOT_PROFILE_END("hardware");

    // Initialize audio for notifications
    BOOT_PROFILE_START("audio");
    Notification::tone_init();
    BOOT_PROFILE_END("audio");

    // Load application settings from NVS (before WiFi/GPS)
    BOOT_PROFILE_START("settings");
    load_app_settings();
    BOOT_PROFILE_END("settings");

    // Initialize GPS but DON'T block boot waiting for a fix. The 15s
    // synchronous wait was 31% of boot on this hardware; GPS rarely
    // cold-starts in 15s anyway, so we'd usually just eat the full
    // timeout. Keep a small (500ms) opportunistic check in case GPS
    // already has a fix from before the boot (warm restart). After
    // boot, the main loop's per-tick gps.encode + a periodic
    // try_gps_sync retry will pick up the time the moment it lands.
    BOOT_PROFILE_START("gps");
    setup_gps();
    if (app_settings.gps_time_sync) {
        INFO("\n=== Time Synchronization ===");
        BOOT_PROFILE_WAIT_START("gps_sync");
        if (!sync_time_from_gps(500)) {  // brief warm-restart check only
            INFO("GPS time sync deferred (will retry async)");
        }
        BOOT_PROFILE_WAIT_END("gps_sync");
    } else {
        INFO("GPS time sync disabled in settings");
    }
    BOOT_PROFILE_END("gps");

    // Initialize WiFi non-blocking. Previously we'd block boot up to
    // 30s waiting for association; with a wrong password the device
    // ate the full 30s and booted broken anyway. The main loop
    // already handles "WiFi just associated" via the
    // last_wifi_connected -> wifi_connected transition (sets up TCP
    // interface and does NTP sync at that point), so blocking here
    // adds nothing except boot latency.
    BOOT_PROFILE_START("wifi");
    setup_wifi();
    BOOT_PROFILE_END("wifi");

    // Log ESP reset reason after WiFi so it reaches UDP logs
    {
        const char* reason_str = "UNKNOWN";
        switch (g_boot_reset_reason) {
            case ESP_RST_POWERON:  reason_str = "POWERON"; break;
            case ESP_RST_SW:       reason_str = "SOFTWARE"; break;
            case ESP_RST_PANIC:    reason_str = "PANIC"; break;
            case ESP_RST_INT_WDT:  reason_str = "INT_WDT"; break;
            case ESP_RST_TASK_WDT: reason_str = "TASK_WDT"; break;
            case ESP_RST_WDT:      reason_str = "WDT"; break;
            case ESP_RST_DEEPSLEEP: reason_str = "DEEPSLEEP"; break;
            case ESP_RST_BROWNOUT: reason_str = "BROWNOUT"; break;
            case ESP_RST_SDIO:     reason_str = "SDIO"; break;
            default: break;
        }
        if (g_boot_reset_reason != ESP_RST_POWERON) {
            WARNING("Reset reason: " + std::string(reason_str) + " (" + std::to_string((int)g_boot_reset_reason) + ")");
        } else {
            INFO("Reset reason: " + std::string(reason_str));
        }
    }

    // Create shared SPI bus mutex (display, LoRa, SD card all share SPI)
    SemaphoreHandle_t spi_mutex = xSemaphoreCreateMutex();
    if (!spi_mutex) {
        ERROR("Failed to create SPI bus mutex!");
    }

    // Try SD card FIRST, before display claims pins — matches LilyGo init order.
    // Uses global SPI (FSPI) with no competing peripheral on the bus.
    BOOT_PROFILE_START("sd_card");
    if (spi_mutex) {
        if (Hardware::TDeck::SDAccess::init(spi_mutex)) {
            INFO("SD card initialized on shared SPI bus");
        } else {
            INFO("SD card not available (no card inserted?)");
        }
    }
    BOOT_PROFILE_END("sd_card");

    // Set SPI mutex on Display before init (null-safe if mutex creation failed)
    Hardware::TDeck::Display::set_spi_mutex(spi_mutex);

    // Initialize LVGL and hardware drivers
    BOOT_PROFILE_START("lvgl");
    setup_lvgl_and_ui();
    BOOT_PROFILE_END("lvgl");

    if (!persistent_storage_ready) {
        configure_loop_watchdog();
        enter_storage_recovery_mode();
        return;
    }

    // Set SPI mutex on LoRa interface (before setup_reticulum creates it)
    if (spi_mutex) {
        SX1262Interface::set_spi_mutex(spi_mutex);
    }

    // Initialize Reticulum (includes LoRa on shared SPI bus)
    BOOT_PROFILE_START("reticulum");
    setup_reticulum();
    BOOT_PROFILE_END("reticulum");

    // Initialize SD logging (SDAccess already initialized above)
    if (Hardware::TDeck::SDAccess::is_ready()) {
        if (Hardware::TDeck::SDLogger::init()) {
            INFO("SD card logging active");
        }
    }

    // Initialize LXMF
    BOOT_PROFILE_START("lxmf");
    setup_lxmf();
    BOOT_PROFILE_END("lxmf");

    // Initialize UI manager
    BOOT_PROFILE_START("ui_manager");
    setup_ui_manager();
    BOOT_PROFILE_END("ui_manager");

    // Now that UIManager has built screens and configured the active
    // one, start the LVGL render task. Doing this any earlier means
    // the LVGL task refreshes its empty default screen on top of the
    // boot splash (visible flash to black), then later refreshes the
    // real UI. Deferring keeps the splash on-screen until the first
    // real frame.
    //
    // Core 1, priority 1 (same as loopTask — round-robin scheduling).
    // Previously priority 2, but that starved loopTask of CPU time
    // during heavy rendering, causing 30s WDT timeouts on loopTask.
    if (!UI::LVGL::LVGLInit::start_task(1, 1)) {
        ERROR("Failed to start LVGL task!");
        while (1) delay(1000);
    }
    INFO("LVGL task started on core 1");

    // Confirm app0 only after the persistent store, LXMF router, UI, and its
    // render task have all initialized successfully. Starting the task is the
    // final fallible boot gate; validating the image before it succeeds would
    // strand the device on an image that can never present a usable UI.
    // Announcements and callback registration remain outside the rollback
    // gate because they are recoverable runtime operations.
    confirm_running_firmware();

    // Publish both reachable destinations together after UIManager has created
    // the LXST destination. Earlier boot stages deliberately do not announce.
    announce_reachable_destinations();

    // Register delivery outcome callbacks to update message status in storage and UI
    router->register_delivered_callback([](LXMF::LXMessage& msg) {
        RNS::Bytes msg_hash = msg.hash();
        INFO("Delivery confirmed for message: " + msg_hash.toHex().substr(0, 16) + "...");
#ifdef PYXIS_TEST_HOOKS
        test_sent_state_update(msg_hash, LXMF::Type::Message::DELIVERED);
#endif
        if (!message_store) return;

        // Transient telemetry is deliberately not stored as chat. Check for a
        // durable message before attempting a state write so its delivery
        // callback remains silent and does not report a false storage error.
        LXMF::LXMessage full_msg = message_store->load_message(msg_hash);
        if (!full_msg.hash()) return;
        if (!message_store->update_message_state(
                msg_hash, LXMF::Type::Message::DELIVERED)) {
            ERROR("Delivered message state persistence failed; UI status not advanced");
            return;
        }
        full_msg.state(LXMF::Type::Message::DELIVERED);
        if (ui_manager) {
            ui_manager->on_message_delivered(full_msg);
        }
    });

    router->register_failed_callback([](LXMF::LXMessage& msg) {
        RNS::Bytes msg_hash = msg.hash();
        INFO("Delivery failed for message: " + msg_hash.toHex().substr(0, 16) + "...");
#ifdef PYXIS_TEST_HOOKS
        test_sent_state_update(msg_hash, LXMF::Type::Message::FAILED);
#endif
        if (!message_store) return;

        // Load the durable chat message first so transient telemetry failures
        // remain silent. UIManager owns the FAILED state write and UI update.
        LXMF::LXMessage full_msg = message_store->load_message(msg_hash);
        if (!full_msg.hash()) return;
        if (ui_manager) {
            ui_manager->on_message_failed(full_msg);
        }
    });

    // Boot profiling complete
    BOOT_PROFILE_COMPLETE();
#ifdef BOOT_PROFILING_ENABLED
    BOOT_PROFILE_SAVE();
#endif

    INFO("\n");
    INFO("╔══════════════════════════════════════╗");
    INFO("║     System Ready - Enjoy!            ║");
    INFO("╚══════════════════════════════════════╝");
    INFO("");

    // The Task Watchdog uses a 60s timeout. Identity/path
    // persistence can spend 5-15s in flash erase/GC, and ESP-IDF's CPU0 WiFi
    // task has previously kept the subscribed CPU0 idle task from running for
    // more than 30s under heavy multicast traffic. The production watchdog must
    // still panic and reboot on a genuine deadlock instead of logging forever.
    //
    // The runtime policy was installed before worker creation. Subscribe
    // loopTask only when it is not already present, and fail loudly if the
    // production watchdog cannot be configured.
    configure_loop_watchdog();

    // Feed the WDT at microReticulum's explicit OS::run_loop() progress points
    // (currently cache cleanup/clear paths). Current path persistence does not
    // invoke this callback, so the main loop measures that whole operation below
    // instead of using a timer-based feed that could conceal a storage hang.
    // Show startup message
    INFO("Press any key to start messaging");
}

// Serial command buffer for web flasher detection
static String serial_cmd_buffer = "";

// Loop step tracker — helps identify which call blocks when device hangs
// Written every loop iteration, printed in 5s heap diagnostic
static volatile uint8_t loop_step = 0;

// Feed WDT and advance loop step tracker
#define LOOP_STEP(n) do { loop_step = (n); esp_task_wdt_reset(); } while(0)

#ifdef PYXIS_TEST_HOOKS
// Test-hook serial command interface for the Mac-side harness. All
// outputs are prefixed `T:OK` or `T:ERR` so the harness can parse them
// out of the regular log stream.
//
// Commands:
//   T:DEST                       — print our delivery dest hash
//   T:ID                         — print our identity hash
//   T:ANN                        — force an announce
//   T:PATHS                      — print known path destination hashes
//   T:HASPATH <hex_dest>         — query path-table membership
//   T:RECALL <hex_dest>          — print app_data hex for that dest
//   T:SEND <hex_dest> <text...>  — queue an outbound DIRECT LXMessage,
//                                  print the message hash on success
//   T:STATE <hex_msg_hash>       — print the LXMessage state if known
//   T:RX [request_id]            — print bounded received-message metadata
//   T:LOOP [request_id]          — print loop timing and memory/stack samples
//   T:SETPROP <hex> <stamp_cost> — configure outbound propagation node
//   T:SENDPROP <hex> <text>      — queue an outbound PROPAGATED message
//   T:SYNCPROP                   — request_messages_from_propagation_node
//   T:SYNCSTATE                  — print current PR_* sync state
//   T:NOMAD <url>                — queue an owner-loop NomadNet page open
//   T:NOMAD_STATUS               — print protocol state and internal heap
static String hex_byte_to_string(const RNS::Bytes& b) { return String(b.toHex().c_str()); }

static RNS::Bytes parse_hex_arg(const String& hex) {
    std::string s = std::string(hex.c_str());
    RNS::Bytes b;
    for (size_t i = 0; i + 1 < s.size(); i += 2) {
        char buf[3] = {s[i], s[i+1], 0};
        b << (uint8_t)strtoul(buf, nullptr, 16);
    }
    return b;
}

// Test payloads are never retained.  Each ring entry owns only a fixed-size
// sequence/length/CRC32 record and at most 32 bytes of hex prefix.
static const size_t TEST_PAYLOAD_PREFIX_BYTES = 32;
struct TestPayloadRecord {
    uint32_t sequence;
    uint32_t byte_length;
    uint32_t crc32;
    char prefix[TEST_PAYLOAD_PREFIX_BYTES * 2 + 1];
    bool truncated;
};

struct TestMemorySample {
    uint32_t internal_free;
    uint32_t internal_largest;
    uint32_t psram_free;
    uint32_t psram_largest;
    uint32_t loop_stack_bytes;
    uint32_t lvgl_stack_bytes;
};

static uint32_t test_crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xffffffffU;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
        }
    }
    return ~crc;
}

static TestPayloadRecord test_make_payload(uint32_t sequence,
                                            const RNS::Bytes& content) {
    TestPayloadRecord record = {};
    record.sequence = sequence;
    record.byte_length = static_cast<uint32_t>(content.size());
    record.crc32 = test_crc32(content.data(), content.size());
    const size_t prefix_size = content.size() < TEST_PAYLOAD_PREFIX_BYTES
        ? content.size() : TEST_PAYLOAD_PREFIX_BYTES;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < prefix_size; ++i) {
        const uint8_t value = content.data()[i];
        record.prefix[i * 2] = hex[value >> 4];
        record.prefix[i * 2 + 1] = hex[value & 0x0fU];
    }
    record.prefix[prefix_size * 2] = '\0';
    record.truncated = content.size() > prefix_size;
    return record;
}

static void test_copy_hex(char* destination, size_t destination_size,
                          const RNS::Bytes& bytes) {
    const std::string hex = bytes.toHex();
    snprintf(destination, destination_size, "%s", hex.c_str());
}

static TestMemorySample test_memory_sample() {
    TestMemorySample sample = {};
    sample.internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    sample.internal_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    sample.psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    sample.psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    // K's API returns raw ESP-IDF high-water-mark bytes, not scaled words.
    sample.loop_stack_bytes = RNS::Instrumentation::stackHighWaterMarkBytes(nullptr);
    TaskHandle_t lvgl_task = UI::LVGL::LVGLInit::get_task_handle();
    sample.lvgl_stack_bytes = lvgl_task
        ? RNS::Instrumentation::stackHighWaterMarkBytes(lvgl_task) : 0;
    return sample;
}

// Sent messages retain metadata only; T:STATE remains a bounded lookup.
struct TestSentEntry {
    // LXMF message hashes are 32 bytes (64 hex characters plus NUL).
    char hash[65];
    TestPayloadRecord payload;
    LXMF::Type::Message::State state;
    bool in_use;
};
static const size_t TEST_SENT_RING = 16;
static TestSentEntry test_sent_ring[TEST_SENT_RING];
static size_t test_sent_head = 0;
static uint32_t test_sent_sequence = 0;
static void test_sent_record(const LXMF::LXMessage& msg) {
    TestSentEntry& entry = test_sent_ring[test_sent_head];
    entry = TestSentEntry{};
    entry.in_use = true;
    entry.state = msg.state();
    test_copy_hex(entry.hash, sizeof(entry.hash), msg.hash());
    entry.payload = test_make_payload(++test_sent_sequence, msg.content());
    test_sent_head = (test_sent_head + 1) % TEST_SENT_RING;
}
static TestSentEntry* test_sent_find(const RNS::Bytes& hash) {
    const std::string hex = hash.toHex();
    for (size_t i = 0; i < TEST_SENT_RING; ++i) {
        if (test_sent_ring[i].in_use && hex == test_sent_ring[i].hash) {
            return &test_sent_ring[i];
        }
    }
    return nullptr;
}

static void test_sent_state_update(const RNS::Bytes& hash,
                                   LXMF::Type::Message::State state) {
    TestSentEntry* entry = test_sent_find(hash);
    if (entry) {
        entry->state = state;
    }
}

static const size_t TEST_RX_STAGE_COUNT = 8;
struct TestRxEntry {
    char source[33];
    TestPayloadRecord payload;
    uint32_t epoch;
    uint8_t stages;
    uint32_t callback_started_ms;
    uint32_t callback_elapsed_ms;
    uint32_t save_elapsed_ms;
    uint32_t ui_elapsed_ms;
    uint8_t loop_step;
    TestMemorySample memory;
    TestMemorySample stage_memory[TEST_RX_STAGE_COUNT];
    bool in_use;
};
static const size_t TEST_RX_RING = 32;
static TestRxEntry test_rx_ring[TEST_RX_RING];
static size_t test_rx_head = 0;
static size_t test_rx_count = 0;
static size_t test_rx_total = 0;
static uint32_t test_epoch = 1;
static uint32_t test_rx_last_sequence = 0;

uint32_t pyxis_test_hook_begin_rx(const ::LXMF::LXMessage& msg) {
    const uint32_t callback_started_ms = millis();
    const uint32_t sequence = ++test_rx_total;
    test_rx_last_sequence = sequence;
    TestRxEntry& entry = test_rx_ring[test_rx_head];
    entry = TestRxEntry{};
    entry.in_use = true;
    entry.epoch = test_epoch;
    entry.payload = test_make_payload(sequence, msg.content());
    test_copy_hex(entry.source, sizeof(entry.source), msg.source_hash());
    entry.stages = static_cast<uint8_t>(1U << PYXIS_TEST_STAGE_CALLBACK_ENTRY);
    entry.callback_started_ms = callback_started_ms;
    entry.callback_elapsed_ms = 0;
    entry.loop_step = loop_step;
    entry.memory = test_memory_sample();
    entry.stage_memory[PYXIS_TEST_STAGE_CALLBACK_ENTRY] = entry.memory;
    test_rx_head = (test_rx_head + 1) % TEST_RX_RING;
    if (test_rx_count < TEST_RX_RING) ++test_rx_count;
    return sequence;
}

static TestRxEntry* test_rx_find(uint32_t sequence) {
    for (size_t i = 0; i < TEST_RX_RING; ++i) {
        TestRxEntry& entry = test_rx_ring[i];
        if (entry.in_use && entry.epoch == test_epoch &&
                entry.payload.sequence == sequence) {
            return &entry;
        }
    }
    return nullptr;
}

void pyxis_test_hook_end_rx(uint32_t sequence) {
    TestRxEntry* entry = test_rx_find(sequence);
    if (!entry) return;
    entry->callback_elapsed_ms = millis() - entry->callback_started_ms;
}

void pyxis_test_hook_record_stage(uint32_t sequence, PyxisTestHookStage stage,
                                  uint32_t elapsed_ms) {
    TestRxEntry* entry = test_rx_find(sequence);
    if (!entry) return;
    if (stage == PYXIS_TEST_STAGE_SAVE_BEGIN) entry->save_elapsed_ms = 0;
    if (stage == PYXIS_TEST_STAGE_SAVE_END) entry->save_elapsed_ms = elapsed_ms;
    if (stage == PYXIS_TEST_STAGE_RENDERED) entry->ui_elapsed_ms = elapsed_ms;
    entry->stages |= static_cast<uint8_t>(1U << static_cast<uint8_t>(stage));
    entry->loop_step = loop_step;
    entry->stage_memory[stage] = test_memory_sample();
    entry->memory = entry->stage_memory[stage];
}

void pyxis_test_hook_record_rx(const ::LXMF::LXMessage& msg) {
    (void)msg;
    pyxis_test_hook_record_stage(test_rx_last_sequence,
                                 PYXIS_TEST_STAGE_RECEIVED, 0);
}

struct TestLoopEntry {
    uint32_t sequence;
    uint32_t epoch;
    uint32_t elapsed_ms;
    uint8_t step;
    TestMemorySample memory;
    bool in_use;
};
static const size_t TEST_LOOP_RING = 32;
static TestLoopEntry test_loop_ring[TEST_LOOP_RING];
static size_t test_loop_head = 0;
static size_t test_loop_count = 0;
static size_t test_loop_total = 0;

void pyxis_test_hook_record_loop(uint8_t step, uint32_t elapsed_ms) {
    TestLoopEntry& entry = test_loop_ring[test_loop_head];
    entry = TestLoopEntry{};
    entry.in_use = true;
    entry.sequence = ++test_loop_total;
    entry.epoch = test_epoch;
    entry.step = step;
    entry.elapsed_ms = elapsed_ms;
    entry.memory = test_memory_sample();
    test_loop_head = (test_loop_head + 1) % TEST_LOOP_RING;
    if (test_loop_count < TEST_LOOP_RING) ++test_loop_count;
}

static void test_clear_records() {
    ++test_epoch;
    if (test_epoch == 0) test_epoch = 1;
    for (size_t i = 0; i < TEST_RX_RING; ++i) test_rx_ring[i].in_use = false;
    for (size_t i = 0; i < TEST_LOOP_RING; ++i) test_loop_ring[i].in_use = false;
    test_rx_head = test_rx_count = test_rx_total = 0;
    test_rx_last_sequence = 0;
    test_loop_head = test_loop_count = test_loop_total = 0;
}

static const char* const test_stage_names[] = {
    "callback_entry", "received", "telemetry_only", "save_failed",
    "saved", "rendered", "save_begin", "save_end",
};
static void test_print_stages(uint8_t stages) {
    bool first = true;
    for (uint8_t i = 0; i < 8; ++i) {
        if (!(stages & (1U << i))) continue;
        if (!first) Serial.print(',');
        Serial.print(test_stage_names[i]);
        first = false;
    }
    if (first) Serial.print("none");
}

static void test_print_stage_memory(const TestRxEntry& entry) {
    Serial.print(" stage_memory=");
    bool first = true;
    for (uint8_t i = 0; i < TEST_RX_STAGE_COUNT; ++i) {
        if (!(entry.stages & (1U << i))) continue;
        if (!first) Serial.print(';');
        first = false;
        const TestMemorySample& sample = entry.stage_memory[i];
        Serial.print(test_stage_names[i]);
        Serial.print(':');
        Serial.print(static_cast<unsigned>(sample.internal_free));
        Serial.print(',');
        Serial.print(static_cast<unsigned>(sample.internal_largest));
        Serial.print(',');
        Serial.print(static_cast<unsigned>(sample.psram_free));
        Serial.print(',');
        Serial.print(static_cast<unsigned>(sample.psram_largest));
        Serial.print(',');
        Serial.print(static_cast<unsigned>(sample.loop_stack_bytes));
        Serial.print(',');
        Serial.print(static_cast<unsigned>(sample.lvgl_stack_bytes));
    }
    if (first) Serial.print("none");
}

static void test_print_short_content(const TestPayloadRecord& record) {
    if (record.truncated || record.byte_length > TEST_PAYLOAD_PREFIX_BYTES) return;
    uint8_t bytes[TEST_PAYLOAD_PREFIX_BYTES];
    for (uint32_t i = 0; i < record.byte_length; ++i) {
        char hex[3] = {record.prefix[i * 2], record.prefix[i * 2 + 1], '\0'};
        bytes[i] = static_cast<uint8_t>(strtoul(hex, nullptr, 16));
        if (bytes[i] < 0x20U || bytes[i] > 0x7eU) return;
    }
    Serial.print(" content=");
    Serial.write(bytes, record.byte_length);
}

static void test_print_header(uint32_t count, uint32_t request) {
    Serial.print("T:OK count=");
    Serial.print(static_cast<unsigned>(count));
    Serial.print(" epoch=");
    Serial.print(static_cast<unsigned>(test_epoch));
    Serial.print(" req=");
    Serial.print(static_cast<unsigned>(request));
    Serial.print(" boot_reset=");
    Serial.print(static_cast<unsigned>(g_boot_reset_reason));
    Serial.print(" boot_step=");
    Serial.println(static_cast<unsigned>(g_boot_lxst_step));
}

static void test_print_rx_entry(const TestRxEntry& entry, uint32_t request) {
    Serial.print("T:RXMSG src=");
    Serial.print(entry.source);
    test_print_short_content(entry.payload);
    Serial.print(" req=");
    Serial.print(static_cast<unsigned>(request));
    Serial.print(" epoch=");
    Serial.print(static_cast<unsigned>(entry.epoch));
    Serial.print(" seq=");
    Serial.print(static_cast<unsigned>(entry.payload.sequence));
    Serial.print(" bytes=");
    Serial.print(static_cast<unsigned>(entry.payload.byte_length));
    Serial.print(" crc=");
    Serial.printf("%08lx", static_cast<unsigned long>(entry.payload.crc32));
    Serial.print(" prefix=");
    Serial.print(entry.payload.prefix);
    Serial.print(" truncated=");
    Serial.print(entry.payload.truncated ? 1 : 0);
    Serial.print(" stages=");
    test_print_stages(entry.stages);
    Serial.print(" callback_ms=");
    Serial.print(static_cast<unsigned>(entry.callback_elapsed_ms));
    Serial.print(" save_ms=");
    Serial.print(static_cast<unsigned>(entry.save_elapsed_ms));
    Serial.print(" ui_ms=");
    Serial.print(static_cast<unsigned>(entry.ui_elapsed_ms));
    Serial.print(" ram_free=");
    Serial.print(static_cast<unsigned>(entry.memory.internal_free));
    Serial.print(" ram_largest=");
    Serial.print(static_cast<unsigned>(entry.memory.internal_largest));
    Serial.print(" psram_free=");
    Serial.print(static_cast<unsigned>(entry.memory.psram_free));
    Serial.print(" psram_largest=");
    Serial.print(static_cast<unsigned>(entry.memory.psram_largest));
    Serial.print(" stack_bytes=");
    Serial.print(static_cast<unsigned>(entry.memory.loop_stack_bytes));
    Serial.print(" lvgl_stack_bytes=");
    Serial.print(static_cast<unsigned>(entry.memory.lvgl_stack_bytes));
    test_print_stage_memory(entry);
    Serial.print(" loop=");
    Serial.println(static_cast<unsigned>(entry.loop_step));
}

static void test_print_loop_entry(const TestLoopEntry& entry, uint32_t request) {
    Serial.print("T:LOOP req=");
    Serial.print(static_cast<unsigned>(request));
    Serial.print(" epoch=");
    Serial.print(static_cast<unsigned>(entry.epoch));
    Serial.print(" seq=");
    Serial.print(static_cast<unsigned>(entry.sequence));
    Serial.print(" step=");
    Serial.print(static_cast<unsigned>(entry.step));
    Serial.print(" elapsed_ms=");
    Serial.print(static_cast<unsigned>(entry.elapsed_ms));
    Serial.print(" ram_free=");
    Serial.print(static_cast<unsigned>(entry.memory.internal_free));
    Serial.print(" ram_largest=");
    Serial.print(static_cast<unsigned>(entry.memory.internal_largest));
    Serial.print(" psram_free=");
    Serial.print(static_cast<unsigned>(entry.memory.psram_free));
    Serial.print(" psram_largest=");
    Serial.print(static_cast<unsigned>(entry.memory.psram_largest));
    Serial.print(" stack_bytes=");
    Serial.print(static_cast<unsigned>(entry.memory.loop_stack_bytes));
    Serial.print(" lvgl_stack_bytes=");
    Serial.println(static_cast<unsigned>(entry.memory.lvgl_stack_bytes));
}

static const char* test_state_name(LXMF::Type::Message::State s) {
    switch (s) {
        case LXMF::Type::Message::GENERATING: return "GENERATING";
        case LXMF::Type::Message::OUTBOUND:   return "OUTBOUND";
        case LXMF::Type::Message::SENDING:    return "SENDING";
        case LXMF::Type::Message::SENT:       return "SENT";
        case LXMF::Type::Message::DELIVERED:  return "DELIVERED";
        case LXMF::Type::Message::REJECTED:   return "REJECTED";
        case LXMF::Type::Message::CANCELLED:  return "CANCELLED";
        case LXMF::Type::Message::FAILED:     return "FAILED";
        default:                              return "UNKNOWN";
    }
}

static void handle_test_hook_command(const String& line) {
    int sep = line.indexOf(' ');
    String cmd = (sep < 0) ? line : line.substring(0, sep);
    String args = (sep < 0) ? "" : line.substring(sep + 1);

    if (cmd == "T:DEST") {
        if (!router) { Serial.println("T:ERR no router"); return; }
        Serial.println(String("T:OK ") + router->delivery_destination().hash().toHex().c_str());
    }
    else if (cmd == "T:ID") {
        Serial.println(String("T:OK ") + identity->hash().toHex().c_str());
    }
    else if (cmd == "T:ANN") {
        if (!router) { Serial.println("T:ERR no router"); return; }
        announce_reachable_destinations();
        Serial.println("T:OK announced");
    }
    else if (cmd == "T:ANNLXST") {
        // T:ANNLXST — force a fresh announce of the lxst.telephony
        // destination independently for protocol diagnostics. Normal LXMF
        // announce paths publish both destinations together.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        ui_manager->announce_lxst();
        Serial.println("T:OK announced");
    }
    else if (cmd == "T:NOMAD") {
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        if (args.length() == 0) { Serial.println("T:ERR usage T:NOMAD <url>"); return; }
        if (!ui_manager->test_nomad_open(std::string(args.c_str()))) {
            Serial.println("T:ERR nomad action queue full");
            return;
        }
        Serial.println("T:OK queued");
    }
    else if (cmd == "T:NOMAD_RELOAD") {
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        if (!ui_manager->test_nomad_reload()) {
            Serial.println("T:ERR nomad action queue full");
            return;
        }
        Serial.println("T:OK queued");
    }
    else if (cmd == "T:LOAD_IMAGES") {
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        if (!ui_manager->test_nomad_load_images()) {
            Serial.println("T:ERR nomad action queue full");
            return;
        }
        Serial.println("T:OK queued");
    }
    else if (cmd == "T:IMG_STATE") {
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        ui_manager->test_nomad_image_state();
    }
    else if (cmd.startsWith("T:NOMAD_SCROLL")) {
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        const int32_t pos = atoi(args.c_str());
        ui_manager->test_nomad_scroll(pos);
        Serial.print("T:OK scrolled ");
        Serial.println(pos);
    }
    else if (cmd == "T:NOMAD_STATUS") {
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        ui_manager->test_nomad_status();
    }
    else if (cmd == "T:PATHS") {
        const auto& path_table = RNS::Transport::path_table();
        Serial.print("T:OK count=");
        Serial.println(String((unsigned)path_table.size()));
        for (const auto& kv : path_table) {
            Serial.print("T:PATH ");
            Serial.println(kv.first.toHex().c_str());
        }
    }
    else if (cmd == "T:HASPATH") {
        RNS::Bytes dest = parse_hex_arg(args);
        if (dest.size() != 16) { Serial.println("T:ERR bad hex"); return; }
        bool has = RNS::Transport::has_path(dest);
        // Diagnostic: also dump whether the in-memory _path_table has it,
        // and the size of each store. They should match when the dual-
        // write fix is working.
        const auto& mem_table = RNS::Transport::path_table();
        bool mem_has = (mem_table.find(dest) != mem_table.end());
        Serial.print("T:OK ");
        Serial.print(has ? "1" : "0");
        Serial.print(" mem=");
        Serial.print(mem_has ? "1" : "0");
        Serial.print(" mem_count=");
        Serial.println(String((unsigned)mem_table.size()));
    }
    else if (cmd == "T:RECALL") {
        RNS::Bytes dest = parse_hex_arg(args);
        if (dest.size() != 16) { Serial.println("T:ERR bad hex"); return; }
        RNS::Bytes app = RNS::Identity::recall_app_data(dest);
        Serial.println(String("T:OK size=") + String((unsigned)app.size())
                       + " hex=" + app.toHex().c_str());
    }
    else if (cmd == "T:HASIDENTITY") {
        // T:HASIDENTITY <hex_dest> — boolean check whether pyxis has
        // an identity cached for this destination hash. Distinct from
        // T:RECALL which only inspects app_data (and "size=0" is
        // ambiguous between "unknown" and "known with empty app_data").
        // Required for harness pre-call wait — the announce_handler
        // populates _known_destinations slightly after path_store, and
        // T:HASPATH succeeding doesn't imply Identity::recall will.
        RNS::Bytes dest = parse_hex_arg(args);
        if (dest.size() != 16) { Serial.println("T:ERR bad hex"); return; }
        RNS::Identity ident = RNS::Identity::recall(dest);
        Serial.println(String("T:OK ") + (ident ? "1" : "0"));
    }
    else if (cmd == "T:SEND" || cmd == "T:SENDOPP") {
        if (!router) { Serial.println("T:ERR no router"); return; }
        int sp = args.indexOf(' ');
        if (sp < 0) { Serial.println("T:ERR usage <cmd> <hex> <text>"); return; }
        String hex = args.substring(0, sp);
        String text = args.substring(sp + 1);
        RNS::Bytes dest_hash = parse_hex_arg(hex);
        if (dest_hash.size() != 16) { Serial.println("T:ERR bad hex"); return; }
        RNS::Identity dest_identity = RNS::Identity::recall(dest_hash);
        RNS::Destination destination(RNS::Type::NONE);
        if (dest_identity) {
            destination = RNS::Destination(dest_identity, RNS::Type::Destination::OUT,
                                           RNS::Type::Destination::SINGLE,
                                           "lxmf", "delivery");
        }
        RNS::Bytes content_b((const uint8_t*)text.c_str(), text.length());
        RNS::Bytes title_b;
        LXMF::Type::Message::Method method = (cmd == "T:SENDOPP")
            ? LXMF::Type::Message::OPPORTUNISTIC
            : LXMF::Type::Message::DIRECT;
        LXMF::LXMessage msg(destination, router->delivery_destination(),
                            content_b, title_b, method);
        if (!dest_identity) msg.destination_hash(dest_hash);
        msg.pack();
        router->handle_outbound(msg);
        test_sent_record(msg);
        Serial.println(String("T:OK hash=") + msg.hash().toHex().c_str()
                       + " state=" + test_state_name(msg.state())
                       + " method=" + (method == LXMF::Type::Message::OPPORTUNISTIC
                                       ? "OPPORTUNISTIC" : "DIRECT"));
    }
    else if (cmd == "T:STATE") {
        RNS::Bytes hash = parse_hex_arg(args);
        TestSentEntry* m = test_sent_find(hash);
        if (!m) { Serial.println("T:ERR not found"); return; }
        Serial.println(String("T:OK state=") + test_state_name(m->state));
    }
    else if (cmd == "T:RX") {
        // count is the total since clear; at most TEST_RX_RING details are
        // emitted, oldest first.  The request/epoch tags reject stale replies.
        const uint32_t request = args.length()
            ? static_cast<uint32_t>(strtoul(args.c_str(), nullptr, 10)) : 0;
        test_print_header(static_cast<uint32_t>(test_rx_total), request);
        for (size_t i = 0; i < test_rx_count; ++i) {
            const size_t index = (test_rx_head + TEST_RX_RING - test_rx_count + i)
                % TEST_RX_RING;
            test_print_rx_entry(test_rx_ring[index], request);
        }
    }
    else if (cmd == "T:RXCLR") {
        test_clear_records();
        Serial.println("T:OK cleared");
    }
    else if (cmd == "T:LOOP") {
        const uint32_t request = args.length()
            ? static_cast<uint32_t>(strtoul(args.c_str(), nullptr, 10)) : 0;
        test_print_header(static_cast<uint32_t>(test_loop_total), request);
        for (size_t i = 0; i < test_loop_count; ++i) {
            const size_t index = (test_loop_head + TEST_LOOP_RING - test_loop_count + i)
                % TEST_LOOP_RING;
            test_print_loop_entry(test_loop_ring[index], request);
        }
    }
    else if (cmd == "T:SETPROP") {
        // T:SETPROP <hex_dest> <stamp_cost> — configure outbound propagation node.
        if (!router) { Serial.println("T:ERR no router"); return; }
        int sp = args.indexOf(' ');
        String hex = (sp < 0) ? args : args.substring(0, sp);
        int stamp_cost = (sp < 0) ? 0 : args.substring(sp + 1).toInt();
        RNS::Bytes node_hash = parse_hex_arg(hex);
        if (node_hash.size() != 16) { Serial.println("T:ERR bad hex"); return; }
        router->set_outbound_propagation_node(node_hash);
        router->set_outbound_propagation_stamp_cost((uint8_t)stamp_cost);
        Serial.println(String("T:OK pn=") + hex + " cost=" + String(stamp_cost));
    }
    else if (cmd == "T:SENDPROP") {
        // T:SENDPROP <hex_dest> <text> — send PROPAGATED via the
        // currently-configured outbound propagation node.
        if (!router) { Serial.println("T:ERR no router"); return; }
        int sp = args.indexOf(' ');
        if (sp < 0) { Serial.println("T:ERR usage T:SENDPROP <hex> <text>"); return; }
        String hex = args.substring(0, sp);
        String text = args.substring(sp + 1);
        RNS::Bytes dest_hash = parse_hex_arg(hex);
        if (dest_hash.size() != 16) { Serial.println("T:ERR bad hex"); return; }
        RNS::Identity dest_identity = RNS::Identity::recall(dest_hash);
        RNS::Destination destination(RNS::Type::NONE);
        if (dest_identity) {
            destination = RNS::Destination(dest_identity, RNS::Type::Destination::OUT,
                                           RNS::Type::Destination::SINGLE,
                                           "lxmf", "delivery");
        }
        RNS::Bytes content_b((const uint8_t*)text.c_str(), text.length());
        RNS::Bytes title_b;
        LXMF::LXMessage msg(destination, router->delivery_destination(),
                            content_b, title_b, LXMF::Type::Message::PROPAGATED);
        if (!dest_identity) msg.destination_hash(dest_hash);
        msg.pack();
        router->handle_outbound(msg);
        test_sent_record(msg);
        Serial.println(String("T:OK hash=") + msg.hash().toHex().c_str()
                       + " state=" + test_state_name(msg.state())
                       + " method=PROPAGATED");
    }
    else if (cmd == "T:SYNCPROP") {
        // T:SYNCPROP — kick off a sync from the configured propagation
        // node. State machine progresses asynchronously; the harness
        // can poll T:SYNCSTATE to track progress.
        if (!router) { Serial.println("T:ERR no router"); return; }
        router->request_messages_from_propagation_node();
        Serial.println("T:OK sync_requested");
    }
    else if (cmd == "T:SYNCSTATE") {
        // T:SYNCSTATE — return the current PR_* state of the prop sync FSM.
        if (!router) { Serial.println("T:ERR no router"); return; }
        Serial.print("T:OK state=");
        Serial.println(String((unsigned)router->get_sync_state()));
    }
    else if (cmd == "T:CALL") {
        // T:CALL <hex_dest> — initiate an outgoing LXST voice call.
        // The state machine progresses asynchronously; harness should
        // poll T:CALL_STATE for IDLE → ... → ACTIVE transitions.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        RNS::Bytes dest_hash = parse_hex_arg(args);
        if (dest_hash.size() != 16) { Serial.println("T:ERR bad hex"); return; }
        // Serial hooks run on loopTask, outside the LVGL task. The production
        // call path mutates screens immediately, so hold the same LVGL lock as
        // other cross-task UI operations.
        UI::LXMF::UIManager::TestCallInitiateResult result;
        { LVGL_LOCK(); result = ui_manager->test_call_initiate(dest_hash); }
        if (result == UI::LXMF::UIManager::TestCallInitiateResult::BUSY) {
            Serial.println("T:ERR busy");
        } else if (result == UI::LXMF::UIManager::TestCallInitiateResult::STARTED) {
            Serial.println(String("T:OK calling=") + args);
        } else {
            Serial.println("T:ERR call_failed");
        }
    }
    else if (cmd == "T:CALL_STATE") {
        // T:CALL_STATE — print the current call FSM state name.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        Serial.print("T:OK state=");
        Serial.println(ui_manager->test_call_state_name());
    }
    else if (cmd == "T:CALL_HANGUP") {
        // T:CALL_HANGUP — tear down the active call.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        // call_hangup() refreshes/deletes LVGL objects; invoking it unlocked
        // from loopTask corrupts LVGL's event list once playback is active.
        { LVGL_LOCK(); ui_manager->test_call_hangup(); }
        Serial.println("T:OK hung_up");
    }
    else if (cmd == "T:CALL_ANSWER") {
        // T:CALL_ANSWER — accept an incoming ring. Only valid when state
        // is INCOMING_RINGING. Used by the harness for pyxis-as-callee
        // interop tests against real LXST.Telephony.Telephone clients.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        if (!ui_manager->test_call_answer()) {
            Serial.println("T:ERR not_ringing");
            return;
        }
        Serial.println("T:OK answered");
    }
    else if (cmd == "T:BLE") {
        // T:BLE on|off — toggle the BLE Mesh interface at runtime + persist
        // to NVS. Used by the harness to bring BLE up for cross-device
        // tests against Android Columba. Mirrors the SettingsScreen save
        // path so the change survives a reboot.
        bool want_on = (args == "on" || args == "1" || args == "true");
        bool want_off = (args == "off" || args == "0" || args == "false");
        if (!want_on && !want_off) {
            // No arg → query current state
            Serial.println(String("T:OK ble_enabled=") + (app_settings.ble_enabled ? "1" : "0"));
            return;
        }
        Preferences prefs;
        // Boot loads ble_en from NVS namespace "settings" — must match here
        // or the change won't survive a reboot.
        prefs.begin("settings", false);
        prefs.putBool("ble_en", want_on);
        prefs.end();
        app_settings.ble_enabled = want_on;
        if (want_on && !ble_interface_impl) {
            INFO("T:BLE on — creating BLE interface");
            void* ble_mem = heap_caps_calloc(1, sizeof(BLEInterface), MALLOC_CAP_SPIRAM);
            ble_interface_impl = new (ble_mem) BLEInterface("BLE");
            ble_interface_impl->setRole(RNS::BLE::Role::DUAL);
            ble_interface_impl->setLocalIdentity(identity->get_public_key().left(16));
            std::string ble_name = "TD-" + identity->get_public_key().toHex().substr(26, 6);
            ble_interface_impl->setDeviceName(ble_name);
            ble_interface = new Interface(ble_interface_impl);
            if (ble_interface->start()) {
                Transport::register_interface(*ble_interface);
                ble_interface_impl->start_task(1, 0);
                Serial.println("T:OK ble_enabled=1 started");
            } else {
                Serial.println("T:ERR ble_start_failed");
            }
        } else if (want_on) {
            // Already exists, just restart
            if (ble_interface->start()) {
                Serial.println("T:OK ble_enabled=1 restarted");
            } else {
                Serial.println("T:ERR ble_restart_failed");
            }
        } else if (ble_interface_impl) {
            // want_off
            ble_interface_impl->stop();
            Serial.println("T:OK ble_enabled=0 stopped");
        } else {
            Serial.println("T:OK ble_enabled=0");
        }
    }
    else if (cmd == "T:LXSTDEST") {
        // T:LXSTDEST — pyxis's lxst.telephony destination hash. Used
        // by the harness to set up pyxis-as-callee tests (the bot
        // dials this hash). Returns "T:ERR not_ready" if the
        // destination hasn't been registered yet (early boot).
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        std::string h = ui_manager->test_lxst_dest_hex();
        if (h.empty()) { Serial.println("T:ERR not_ready"); return; }
        Serial.println(String("T:OK ") + h.c_str());
    }
    else if (cmd == "T:CALL_STATS") {
        // T:CALL_STATS — return audio frame counters for the most recent
        // call. tx = frames sent over the wire (encoded by capture path),
        // rx = frames received and queued for playback (decoded). Both
        // are reset on call_initiate.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        Serial.print("T:OK tx=");
        Serial.print((unsigned long)ui_manager->test_call_audio_tx_count());
        Serial.print(" rx=");
        Serial.print((unsigned long)ui_manager->test_call_audio_rx_count());
        Serial.print(" state=");
        Serial.println(ui_manager->test_call_state_name());
    }
    else if (cmd == "T:CALL_QOS") {
        // T:CALL_QOS — wire-level audio fidelity counters from the
        // playback decode path. decode_ok = frames Codec2 successfully
        // decoded into PCM; decode_fail = frames it rejected (bad mode
        // header, corrupt subframe, internal codec error). pcm_n /
        // pcm_ss = sample count + cumulative sum-of-squares the harness
        // divides into RMS for content-level validation. With a peer
        // injecting a 1kHz sine at peak P the expected RMS = P/√2.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        Serial.print("T:OK decode_ok=");
        Serial.print((unsigned long)ui_manager->test_call_decode_ok());
        Serial.print(" decode_fail=");
        Serial.print((unsigned long)ui_manager->test_call_decode_fail());
        Serial.print(" pcm_n=");
        Serial.print((unsigned long)ui_manager->test_call_pcm_sample_count());
        Serial.print(" pcm_ss=");
        Serial.print((unsigned long long)ui_manager->test_call_pcm_sum_squares());
        Serial.print(" state=");
        Serial.println(ui_manager->test_call_state_name());
    }
    else if (cmd == "T:CALL_PROFILE") {
        // T:CALL_PROFILE [hex] — get/set pyxis's production Codec2 profile.
        // No arg: print current. With arg: set.
        // Only 0x10 (ULBW/700C) is valid; wider profiles violate the LoRa budget.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        if (args.length() == 0) {
            int p = ui_manager->test_call_get_profile();
            Serial.print("T:OK profile=0x");
            if (p < 16) Serial.print("0");
            Serial.println(String(p, HEX));
            return;
        }
        int profile = (int)strtol(args.c_str(), nullptr, 0);
        if (!ui_manager->test_call_set_profile(profile)) {
            Serial.println("T:ERR unsupported profile (ULBW 0x10 required)");
            return;
        }
        Serial.print("T:OK profile=0x");
        if (profile < 16) Serial.print("0");
        Serial.println(String(profile, HEX));
    }
    else if (cmd == "T:SHOW") {
        // T:SHOW <name> — switch the UI to a named screen. Used by
        // scripts/screenshot.py --all to drive a full doc capture.
        // Names match UIManager's show_* methods; chat/qr/call need
        // additional state (peer hash / identity / active call) and
        // are not exposed here.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        if (args == "home") {
            ui_manager->show_home();
        } else if (args == "conversation_list") {
            ui_manager->show_conversation_list();
        } else if (args == "compose") {
            ui_manager->show_compose();
        } else if (args == "announces") {
            ui_manager->show_announces();
        } else if (args == "status") {
            ui_manager->show_status();
        } else if (args == "settings") {
            ui_manager->show_settings();
        } else if (args == "propagation_nodes") {
            ui_manager->show_propagation_nodes();
        } else if (args == "nomadnet") {
            ui_manager->show_nomadnet();
        } else {
            Serial.print("T:ERR unknown screen ");
            Serial.println(args);
            return;
        }
        Serial.print("T:OK shown ");
        Serial.println(args);
    }
    else if (cmd == "T:SCREENSHOT") {
        // T:SCREENSHOT — capture the active LVGL screen as RGB565 and
        // dump base64 over USB-CDC. Decoder is scripts/screenshot.py.
        //
        // Wire format:
        //   T:SCREENSHOT BEGIN W=<w> H=<h> FMT=rgb565<be|le> BYTES=<n>
        //   <base64 line, 76 chars max>
        //   <base64 line>
        //   ...
        //   T:SCREENSHOT END
        //
        // The host script reads until "T:SCREENSHOT END", concatenates
        // all lines between the markers, base64-decodes, and converts
        // to PNG. FMT carries the byte order (`be` when LV_COLOR_16_SWAP
        // is on, `le` otherwise) so the decoder doesn't have to guess.
        // Hold the LVGL lock ONLY for the snapshot: lv_snapshot_take() copies
        // the screen pixels into a freshly-allocated buffer, so live LVGL state
        // isn't touched during the ~18s base64 serial dump below. Holding the
        // recursive mutex across the whole dump blocks the LVGL render task and
        // trips the 5s LVGLLock timeout assert (LVGLLock.h) in debug builds.
        lv_img_dsc_t* snap = nullptr;
        {
            LVGL_LOCK();
            lv_obj_t* scr = lv_scr_act();
            if (!scr) {
                Serial.println("T:ERR no active screen");
                return;
            }
            snap = lv_snapshot_take(scr, LV_IMG_CF_TRUE_COLOR);
        }
        if (!snap || !snap->data) {
            if (snap) { LVGL_LOCK(); lv_snapshot_free(snap); }
            Serial.println("T:ERR snapshot failed (PSRAM exhausted?)");
            return;
        }
        const uint16_t w = snap->header.w;
        const uint16_t h = snap->header.h;
        const uint32_t bytes = snap->data_size;
#if LV_COLOR_16_SWAP
        const char* fmt = "rgb565be";
#else
        const char* fmt = "rgb565le";
#endif
        Serial.print("T:SCREENSHOT BEGIN W=");
        Serial.print(w);
        Serial.print(" H=");
        Serial.print(h);
        Serial.print(" FMT=");
        Serial.print(fmt);
        Serial.print(" BYTES=");
        Serial.println(bytes);

        static const char b64[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        const uint8_t* p = snap->data;
        uint32_t remaining = bytes;
        char line[80];
        size_t line_len = 0;
        // Encode in 3-byte → 4-char groups; flush at 76-char boundary
        // so the host script can read line-by-line.
        while (remaining >= 3) {
            uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
            line[line_len++] = b64[(v >> 18) & 0x3f];
            line[line_len++] = b64[(v >> 12) & 0x3f];
            line[line_len++] = b64[(v >> 6) & 0x3f];
            line[line_len++] = b64[v & 0x3f];
            p += 3;
            remaining -= 3;
            if (line_len >= 76) {
                line[line_len] = '\0';
                Serial.println(line);
                line_len = 0;
            }
        }
        if (remaining > 0) {
            uint32_t v = (uint32_t)p[0] << 16;
            if (remaining == 2) v |= (uint32_t)p[1] << 8;
            line[line_len++] = b64[(v >> 18) & 0x3f];
            line[line_len++] = b64[(v >> 12) & 0x3f];
            line[line_len++] = (remaining == 2) ? b64[(v >> 6) & 0x3f] : '=';
            line[line_len++] = '=';
        }
        if (line_len > 0) {
            line[line_len] = '\0';
            Serial.println(line);
        }
        Serial.println("T:SCREENSHOT END");
        { LVGL_LOCK(); lv_snapshot_free(snap); }
    }
    else if (cmd == "T:CALL_INJECT") {
        // T:CALL_INJECT <on|off> [freq_hz] [amp_pct]
        // Replace mic capture with a synthesized sine wave for the
        // active call (bypasses ES7210 + voice filters). The bot
        // decodes pyxis's audio packets and computes RMS over the
        // decoded PCM — should match the expected sine energy.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        int sp = args.indexOf(' ');
        String on_off = (sp < 0) ? args : args.substring(0, sp);
        bool enabled = (on_off == "on" || on_off == "1" || on_off == "true");
        int freq = 1000;
        float amp = 0.5f;
        if (sp >= 0) {
            String rest = args.substring(sp + 1);
            int sp2 = rest.indexOf(' ');
            if (sp2 < 0) {
                freq = rest.toInt();
            } else {
                freq = rest.substring(0, sp2).toInt();
                amp = rest.substring(sp2 + 1).toFloat();
            }
            if (freq <= 0) freq = 1000;
            if (amp <= 0.f || amp > 1.f) amp = 0.5f;
        }
        ui_manager->test_call_set_inject_sine(enabled, freq, amp);
        Serial.print("T:OK inject=");
        Serial.print(enabled ? "on" : "off");
        Serial.print(" freq=");
        Serial.print(freq);
        Serial.print(" amp=");
        Serial.println(amp, 3);
    }
    else if (cmd == "T:LOOPBACK") {
        // T:LOOPBACK <on|off> — self-contained audio loopback test mode.
        // "on" resets the PCM byte offset to 0, starts mic capture + speaker
        // playback, enables the local loopback path (capture -> encode ->
        // frame -> parse -> decode, all on core 1) and arms the decoded-PCM
        // dump over UDP multicast 239.0.99.99:9998 for the Mac harness.
        // "off" stops/disarms. The Codec2 mode is whatever T:CALL_PROFILE
        // selected. Does NOT require a real call/link.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        String on_off = args;
        on_off.trim();
        bool enabled  = (on_off == "on"  || on_off == "1" || on_off == "true");
        bool disabled = (on_off == "off" || on_off == "0" || on_off == "false");
        if (!enabled && !disabled) {
            Serial.println("T:ERR usage: T:LOOPBACK on|off");
            return;
        }
        if (enabled) {
            ui_manager->start_loopback();
            Serial.print("T:OK loopback=on active=");
            Serial.println(ui_manager->is_loopback() ? "1" : "0");
        } else {
            ui_manager->stop_loopback();
            Serial.println("T:OK loopback=off");
        }
    }
    else if (cmd == "T:RAWMIC") {
        // T:RAWMIC <on|off> — like T:LOOPBACK, but dumps the RAW de-interleaved mic
        // PCM (pre-filter, pre-codec) over UDP 239.0.99.99:9998 instead of the decoded
        // round-trip. Isolates the ES7210 capture from the codec so the harness sees
        // exactly what the mic produces. Reuses the loopback plumbing; the playback
        // decoded-dump is suppressed while g_rawmic_mode is set.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        String on_off = args;
        on_off.trim();
        bool enabled  = on_off.startsWith("on") || on_off == "1" || on_off == "true";
        bool disabled = (on_off == "off" || on_off == "0" || on_off == "false");
        if (!enabled && !disabled) {
            Serial.println("T:ERR usage: T:RAWMIC on[ stage]|off  (stage 0=rawI2S 1=pre-filter 2=post-filter)");
            return;
        }
        if (enabled) {
            // optional trailing stage: "T:RAWMIC on 2" -> dump the post-filter tap
            int sp = on_off.indexOf(' ');
            g_rawmic_stage = (sp >= 0) ? on_off.substring(sp + 1).toInt() : 0;
            g_rawmic_mode = true;
            ui_manager->start_loopback();
            Serial.print("T:OK rawmic=on stage=");
            Serial.print(g_rawmic_stage);
            Serial.print(" active=");
            Serial.println(ui_manager->is_loopback() ? "1" : "0");
        } else {
            ui_manager->stop_loopback();
            g_rawmic_mode = false;
            Serial.println("T:OK rawmic=off");
        }
    }
    else if (cmd == "T:REG") {
        // T:REG <hexaddr> [hexval] — read (1 arg) or write (2 args) an ES7210 register over I2C
        // at runtime. Probes the mic analog config (MICBIAS 0x41/0x42, VMID 0x40, ADC DC-block
        // HPF 0x22/0x23) live while capturing, without reflashing for each guess.
        String a = args; a.trim();
        if (a.length() == 0) { Serial.println("T:ERR usage: T:REG <hexaddr> [hexval]"); return; }
        int sp = a.indexOf(' ');
        if (sp < 0) {
            int addr = (int)strtol(a.c_str(), nullptr, 16);
            Serial.printf("T:OK reg[0x%02X]=0x%02X\n", addr & 0xff, pyxis_es7210_read_reg(addr) & 0xff);
        } else {
            int addr = (int)strtol(a.substring(0, sp).c_str(), nullptr, 16);
            int val  = (int)strtol(a.substring(sp + 1).c_str(), nullptr, 16);
            pyxis_es7210_write_reg(addr, val);
            Serial.printf("T:OK wrote reg[0x%02X]=0x%02X\n", addr & 0xff, val & 0xff);
        }
    }
    else if (cmd == "T:RECORD") {
        // T:RECORD <secs> — record raw CH0 mic (16kHz) into a PSRAM buffer. Start the capture
        // first with T:RAWMIC on (so any MICBIAS/regs set via T:REG persist), then T:RECORD.
        if (!ui_manager) { Serial.println("T:ERR no ui_manager"); return; }
        int secs = args.toInt(); if (secs < 1) secs = 6; if (secs > 8) secs = 8;
        if (!g_rec_mutex) { Serial.println("T:ERR record mutex unavailable"); return; }

        uint32_t new_cap = (uint32_t)secs * 32000;  // full interleaved: 16kHz * 2 TDM channels
        int16_t* new_buf = (int16_t*)heap_caps_malloc((size_t)new_cap * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (!new_buf) { Serial.println("T:ERR record alloc failed"); return; }

        if (!ui_manager->is_loopback()) ui_manager->start_loopback();
        if (!ui_manager->is_loopback()) {
            free(new_buf);
            Serial.println("T:ERR record capture start failed");
            return;
        }

        xSemaphoreTake(g_rec_mutex, portMAX_DELAY);
        int16_t* old_buf = g_rec_buf;
        g_rec_active = false;
        g_rec_buf = new_buf;
        g_rec_cap = new_cap;
        g_rec_pos = 0;
        g_rec_active = true;
        xSemaphoreGive(g_rec_mutex);
        if (old_buf) free(old_buf);

        Serial.print("T:OK recording "); Serial.print(secs); Serial.print("s ");
        Serial.print((unsigned long)g_rec_cap); Serial.println(" samples (16kHz x2ch interleaved)");
    }
    else if (cmd == "T:DUMPREC") {
        // Transfer a completed recording as checksummed hex between REC_BEGIN/REC_END markers.
        // Snapshot under the recorder mutex; serial commands run on loopTask, so no new
        // recording can replace this buffer until the dump command returns.
        if (!g_rec_mutex) { Serial.println("T:ERR no recording"); return; }
        xSemaphoreTake(g_rec_mutex, portMAX_DELAY);
        if (g_rec_active) {
            xSemaphoreGive(g_rec_mutex);
            Serial.println("T:ERR recording active");
            return;
        }
        int16_t* dump_buf = g_rec_buf;
        uint32_t n = g_rec_pos;
        xSemaphoreGive(g_rec_mutex);
        if (!dump_buf || n == 0) { Serial.println("T:ERR no recording"); return; }
        uint32_t sum = 0;
        for (uint32_t i = 0; i < n; i++) sum += (uint16_t)dump_buf[i];
        Serial.print("REC_BEGIN "); Serial.print((unsigned long)n);
        Serial.print(" 16000 "); Serial.println((unsigned long)sum);
        static char line[520];
        for (uint32_t i = 0; i < n; ) {
            int p = 0;
            for (int k = 0; k < 128 && i < n; k++, i++) p += sprintf(line + p, "%04X", (uint16_t)dump_buf[i]);
            line[p] = 0; Serial.println(line);
        }
        Serial.println("REC_END");
    }
    else {
        Serial.print("T:ERR unknown cmd ");
        Serial.println(cmd);
    }
}
#endif // PYXIS_TEST_HOOKS

#ifdef PYXIS_NOMAD_LINK_DIAGNOSTIC
// Minimal diagnostic command surface. Keep this separate from the broad test
// handler so audio, UDP, message rings and unrelated protocol hooks do not enter
// the production-footprint Link measurement image.
static bool nomad_suspend_nonessential = false;

static bool decode_vector_hex(const char* hex, uint8_t* output, size_t output_size) {
    for (size_t i = 0; i < output_size; ++i) {
        const char high = hex[i * 2];
        const char low = hex[i * 2 + 1];
        const int high_value = high >= 'a' ? high - 'a' + 10 : high - '0';
        const int low_value = low >= 'a' ? low - 'a' + 10 : low - '0';
        if (high_value < 0 || high_value > 15 || low_value < 0 || low_value > 15) return false;
        output[i] = static_cast<uint8_t>((high_value << 4) | low_value);
    }
    return hex[output_size * 2] == '\0';
}

static void run_nomad_crypto_vector() {
    using RNS::Bytes;
    using RNS::Cryptography::Ed25519PrivateKey;
    using RNS::Cryptography::X25519PrivateKey;

    uint8_t x_private[32], x_peer[32], x_public[32], x_shared[32];
    uint8_t ed_private[32], ed_public[32], ed_signature[64], hkdf_expected[64];
    uint8_t ikm[32], salt[16];
    bool fixture_ok =
        decode_vector_hex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", x_private, sizeof(x_private)) &&
        decode_vector_hex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f", x_peer, sizeof(x_peer)) &&
        decode_vector_hex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", x_public, sizeof(x_public)) &&
        decode_vector_hex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", x_shared, sizeof(x_shared)) &&
        decode_vector_hex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", ed_private, sizeof(ed_private)) &&
        decode_vector_hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", ed_public, sizeof(ed_public)) &&
        decode_vector_hex("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b", ed_signature, sizeof(ed_signature)) &&
        decode_vector_hex("2bc3faec9f360e81e77086b6e17a9ce8722a4cb3bc0ed90b4d78d37036e43a0f87f4827f9c7d1f4b72c9340e43f04a034051d0856816eae0164f7d0af7a06d76", hkdf_expected, sizeof(hkdf_expected));
    for (uint8_t i = 0; i < sizeof(ikm); ++i) ikm[i] = i;
    for (uint8_t i = 0; i < sizeof(salt); ++i) salt[i] = i;

    const uint32_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    bool xpub_ok = false, xdh_ok = false, edpub_ok = false, edsig_ok = false, hkdf_ok = false;
    try {
        auto x_key = X25519PrivateKey::from_private_bytes(Bytes(x_private, sizeof(x_private)));
        xpub_ok = x_key->public_key()->public_bytes() == Bytes(x_public, sizeof(x_public));
        xdh_ok = x_key->exchange(Bytes(x_peer, sizeof(x_peer))) == Bytes(x_shared, sizeof(x_shared));
        auto ed_key = Ed25519PrivateKey::from_private_bytes(Bytes(ed_private, sizeof(ed_private)));
        edpub_ok = ed_key->public_key()->public_bytes() == Bytes(ed_public, sizeof(ed_public));
        edsig_ok = ed_key->sign(Bytes::NONE) == Bytes(ed_signature, sizeof(ed_signature));
        hkdf_ok = RNS::Cryptography::hkdf(64, Bytes(ikm, sizeof(ikm)), Bytes(salt, sizeof(salt))) ==
                  Bytes(hkdf_expected, sizeof(hkdf_expected));
    } catch (...) {
        fixture_ok = false;
    }
    const uint32_t after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const bool pass = fixture_ok && xpub_ok && xdh_ok && edpub_ok && edsig_ok && hkdf_ok;
    Serial.printf("T:CRYPTO_VECTOR %s xpub=%d xdh=%d edpub=%d edsig=%d hkdf=%d before=%u after=%u\n",
                  pass ? "PASS" : "FAIL", xpub_ok, xdh_ok, edpub_ok, edsig_ok, hkdf_ok, before, after);
}

static void handle_nomad_link_diagnostic_command(const String& line) {
    if (line == "T:CRYPTO_VECTOR") {
        run_nomad_crypto_vector();
        return;
    }
    if (line == "T:NOMAD_MODE NORMAL") {
        nomad_suspend_nonessential = false;
        Serial.println("T:OK mode=NORMAL");
        return;
    }
    if (line == "T:NOMAD_MODE SUSPEND") {
        nomad_suspend_nonessential = true;
        Serial.println("T:OK mode=SUSPEND");
        return;
    }
    if (!ui_manager) {
        Serial.println("T:ERR no ui_manager");
        return;
    }
    if (line == "T:NOMAD_STATUS") {
        ui_manager->test_nomad_status();
        return;
    }
    if (line.startsWith("T:NOMAD ")) {
        const String address = line.substring(8);
        if (address.length() == 0) {
            Serial.println("T:ERR usage T:NOMAD <url>");
        } else if (ui_manager->test_nomad_open(std::string(address.c_str()))) {
            Serial.println("T:OK queued");
        } else {
            Serial.println("T:ERR nomad action queue full");
        }
        return;
    }
    Serial.println("T:ERR unknown nomad diagnostic command");
}
#endif

void loop() {
    esp_task_wdt_reset();

    // Handle OTA updates (must be called frequently)
    ArduinoOTA.handle();

    // Handle serial commands for web flasher detection + (under
    // PYXIS_TEST_HOOKS) the harness command interface. Buffer up to
    // 1024 chars so long T:SEND payloads work.
    while (Serial.available()) {
        char c = Serial.read();
        if (c == '\n' || c == '\r') {
            serial_cmd_buffer.trim();
            if (serial_cmd_buffer == "VERSION") {
                Serial.println(String(FIRMWARE_NAME) + " v" + FIRMWARE_VERSION);
            } else if (serial_cmd_buffer == "BOOTLOADER") {
                Serial.println("ENTERING_BOOTLOADER");
                Serial.flush();
                delay(100);
                // Set RTC flag to force download mode on next reset
                REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
                esp_restart();
            }
#ifdef PYXIS_TEST_HOOKS
            else if (serial_cmd_buffer.startsWith("T:")) {
                handle_test_hook_command(serial_cmd_buffer);
            }
#elif defined(PYXIS_NOMAD_LINK_DIAGNOSTIC)
            else if (serial_cmd_buffer.startsWith("T:NOMAD") || serial_cmd_buffer == "T:CRYPTO_VECTOR") {
                handle_nomad_link_diagnostic_command(serial_cmd_buffer);
            }
#endif
            serial_cmd_buffer = "";
        } else if (serial_cmd_buffer.length() < 1024) {
            serial_cmd_buffer += c;
        }
    }

    LOOP_STEP(1);  // LVGL task_handler
    // Handle LVGL rendering (must be called frequently for smooth UI)
    UI::LVGL::LVGLInit::task_handler();

    LOOP_STEP(2);  // Display health
    // Monitor display health
    Hardware::TDeck::Display::log_health();

    if (storage_recovery_mode) {
        delay(10);
        return;
    }

    // Handle deferred WiFi reconnect (from LVGL task)
    LOOP_STEP(3);  // WiFi reconnect check
    if (wifi_reconnect_pending) {
        wifi_reconnect_pending = false;
        INFO(("Reconnecting WiFi to: " + pending_wifi_ssid).c_str());
#ifdef PYXIS_TEST_HOOKS
        udp_log_ready = false;  // Suspend UDP logging during WiFi transition
#endif
        WiFi.disconnect();
        delay(100);
        WiFi.begin(pending_wifi_ssid.c_str(), pending_wifi_password.c_str());

        uint32_t start = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
            esp_task_wdt_reset();
            delay(100);
        }

        if (WiFi.status() == WL_CONNECTED) {
#ifdef PYXIS_TEST_HOOKS
            udp_log_init();  // Rebind to new WiFi interface IP
            udp_log_ready = true;  // Resume UDP logging
#endif
            INFO(("WiFi connected! IP: " + WiFi.localIP().toString()).c_str());
        } else {
            WARNING("WiFi reconnection failed");
        }
        pending_wifi_ssid = "";
        pending_wifi_password = "";
    }

    // Browser actions are published from LVGL without touching protocol state.
    // Service one before accepting another synchronous inbound packet/Resource
    // pass so a heard-node Open immediately displays cache/transport feedback,
    // and Back/Home cancellation cannot be starved by network work.
    if (ui_manager) ui_manager->service_nomad_user_action();
    const bool nomad_link_pending = ui_manager && ui_manager->nomad_link_pending();
#ifdef PYXIS_NOMAD_LINK_DIAGNOSTIC
    const bool nomad_busy = nomad_suspend_nonessential && nomad_link_pending;
#else
    const bool nomad_busy = false;
#endif

    // Process Reticulum
    LOOP_STEP(4);  // reticulum->loop()
#ifdef PYXIS_TEST_HOOKS
    const uint32_t test_dispatch_started_ms = millis();
#endif
    {
        UI::LXMF::RouterLock router_lock;
        if (router_lock.acquired()) reticulum->loop();
    }
#ifdef PYXIS_TEST_HOOKS
    // Keep transport-boundary evidence even if the UI callback never runs.
    // Measure the dispatch itself, rather than time spent earlier in loop().
    pyxis_test_hook_record_loop(loop_step, millis() - test_dispatch_started_ms);
#endif

    // Best-effort instantaneous RSSI sampling is main-loop owned and enabled
    // only for the dedicated view. The interface skips TX and SPI contention.
    if (lora_interface_impl && ui_manager && ui_manager->radio_activity_visible()) {
        lora_interface_impl->sample_radio_activity(millis());
    }

    // Pump TX audio immediately after Reticulum — low-latency path that
    // bypasses LVGL lock and all other loop steps.  No-ops when not in a call.
    if (ui_manager) {
        ui_manager->pump_call_tx();
    }

    // Service UI-owned actions immediately after transport polling. In
    // particular, NomadNet Back/Open must render before the periodic
    // persistence boundary below, which can spend 5-15 seconds in flash GC.
    LOOP_STEP(5);  // UI manager update
    if (ui_manager) {
        ui_manager->update();
    }

    // Periodically persist identity/transport data (display names, paths, etc.)
    // NOTE: Persistence writes 40-50 entries via microStore (which routes
    // through the new microStore::FileSystem to SPIFFS or whichever backend
    // is configured). Sector erases (100ms each) can stretch the call to
    // 5-15s. Current upstream persistence does not expose a per-entry progress
    // callback; measure the complete operation and let TWDT recover a true hang.
    //
    // Upstream microReticulum @ 0.3.0 unified persistence into a single
    // Reticulum::should_persist_data() entry point — the fork had a
    // separate Identity::should_persist_data() for a 5s fast-flush of known
    // destinations. That fast cadence is folded into microStore's dirty-
    // tracking; the explicit Identity::should_persist_data() call has been
    // dropped here. (If we observe excessive lost-known-destinations after
    // crashes, revisit microStore's flush cadence rather than re-adding
    // the fork-only Identity API.)
    LOOP_STEP(6);  // persist data
    if (!nomad_busy) {
        uint32_t persistence_started_ms = millis();
        reticulum->should_persist_data();
        uint32_t persistence_elapsed_ms = millis() - persistence_started_ms;
        if (persistence_elapsed_ms > 1000) {
            WARNINGF("Reticulum persistence stalled loopTask for %lu ms (TWDT limit is 60000 ms)",
                     (unsigned long)persistence_elapsed_ms);
        }
    }
    esp_task_wdt_reset();

    // Reticulum::loop() above polls every registered interface exactly once.
    // Do not poll TCP/LoRa/BLE again here; BLE additionally enforces dedicated
    // task ownership when its worker is running.

    // Process LXMF router queues under the same serialization domain used by
    // Reticulum and location-message admission.
    LOOP_STEP(7);  // Router processing
    {
        UI::LXMF::RouterLock router_lock;
        if (router_lock.acquired() && router) {
            if (ble_interface_impl) ble_interface_impl->drain_inbound(4);
            router->process_outbound();
            router->process_inbound();
            router->process_sync();
        }
    }

    LOOP_STEP(8);  // Memory monitor
    // Process deferred memory monitor logging (flag set by timer callback)
    MEMORY_MONITOR_POLL();

    // Periodic announce (using interval from settings)
    LOOP_STEP(9);  // Periodic tasks
    if (!nomad_busy && app_settings.announce_interval > 0) {  // 0 = disabled
        uint32_t announce_interval_ms = app_settings.announce_interval * 1000;
        if (millis() - last_announce > announce_interval_ms) {
            // Announce if any interface is online
            bool has_online_interface = (tcp_interface && tcp_interface->online()) ||
                                        (lora_interface && lora_interface->online()) ||
                                        (ble_interface && ble_interface->online());
            if (router && has_online_interface) {
                UI::LXMF::RouterLock router_lock;
                if (router_lock.acquired()) {
                    announce_reachable_destinations();
                    INFO("Periodic announce sent (interval: " + std::to_string(app_settings.announce_interval) + "s)");
                }
            }
        }
    }

    // Periodic propagation sync (fetch messages from prop node)
    if (!nomad_busy && app_settings.sync_interval > 0 && router) {  // 0 = disabled
        bool should_sync = false;
        uint32_t now = millis();

        // Initial sync after boot delay
        if (!initial_sync_done && now > INITIAL_SYNC_DELAY) {
            should_sync = true;
            initial_sync_done = true;
            INFO("Initial propagation sync after boot delay");
        }
        // Periodic sync
        else if (initial_sync_done) {
            uint32_t sync_interval_ms = app_settings.sync_interval * 1000;
            if (now - last_sync > sync_interval_ms) {
                should_sync = true;
            }
        }

        if (should_sync) {
            // Only sync if TCP is online (propagation nodes need network)
            bool tcp_online = tcp_interface && tcp_interface->online();
            if (tcp_online) {
                UI::LXMF::RouterLock router_lock;
                if (router_lock.acquired()) {
                    router->request_messages_from_propagation_node();
                    last_sync = now;
                    INFO("Periodic propagation sync (interval: " + std::to_string(app_settings.sync_interval / 3600) + " hours)");
                }
            }
        }
    }

    // Check for TCP reconnection (handles rapid disconnect/reconnect)
    if (tcp_interface_impl && tcp_interface_impl->check_reconnected()) {
        INFO("TCP interface reconnected - sending announce");
        if (router && !nomad_busy) {
            delay(500);  // Brief stabilization delay
            UI::LXMF::RouterLock router_lock;
            if (router_lock.acquired()) {
                announce_reachable_destinations();
            }
        }
        last_tcp_online = true;
    }

    // Drain any pending NTP probe (non-blocking, no-op when not pending).
    // on_wifi_connected kicks NTP off without blocking; this polls each
    // pass until the SNTP task lands the time or NTP_TIMEOUT_MS elapses.
    pump_ntp_sync_if_pending();

    // Periodic RNS status check (check all interfaces)
    if (millis() - last_status_check > STATUS_CHECK_INTERVAL) {
        last_status_check = millis();

        // Start TCP interface + run one-shot NTP/OTA/UDP setup when
        // WiFi becomes available. on_wifi_connected is idempotent
        // (guarded by _wifi_post_connect_done) so it's safe whether
        // the connect happened during boot or here later.
        bool wifi_connected = (WiFi.status() == WL_CONNECTED);
        if (wifi_connected && !last_wifi_connected) {
            INFO("WiFi connected (post-boot) — running on_wifi_connected");
            on_wifi_connected();
            // AutoInterface init at boot fails its WiFi-connected gate
            // because WiFi typically associates 2-5s after the boot
            // block runs. Retry here once WiFi actually lands. Also handles
            // reconnect: the old `!auto_interface_impl` guard meant this only
            // ran on the first connect, so after a WiFi drop AutoInterface kept
            // stale multicast sockets and peers never rediscovered until reboot.
            // start_auto_interface() is idempotent — its else-if(!online())
            // branch rebinds the sockets on a reconnect.
            if (app_settings.auto_enabled) {
                start_auto_interface();
            }
        }
        // A failed worker allocation leaves the interface unregistered. Retry
        // at the bounded status cadence instead of accepting a dead setting.
        if (wifi_connected && app_settings.tcp_enabled && !tcp_interface_registered) {
            start_tcp_interface();
        }
        // Backstop auto-reconnect: WiFi.setAutoReconnect() handles most drops in
        // the background, but not every disconnect reason — without an explicit
        // retry the device can sit offline until a reboot (which is exactly what
        // happened). While down, re-issue begin() every ~15s. Non-blocking; the
        // connected-edge above picks up once association lands.
        static uint32_t last_wifi_retry = 0;
        if (wifi_connected) {
            last_wifi_retry = 0;  // re-arm the grace period for the next drop
        } else if (app_settings.wifi_ssid.length() > 0) {
            // Arm the timer on the first disconnected tick rather than firing
            // immediately, so we don't interrupt the in-progress boot association
            // (or setAutoReconnect's own retry) with a redundant begin() that
            // would reset the WiFi state machine. First real retry is ~15s later.
            uint32_t nowms = millis();
            if (last_wifi_retry == 0) {
                last_wifi_retry = nowms;
            } else if ((nowms - last_wifi_retry) >= 15000) {
                last_wifi_retry = nowms;
                INFO("WiFi down — attempting reconnect");
                WiFi.begin(app_settings.wifi_ssid.c_str(), app_settings.wifi_password.c_str());
            }
        }
        last_wifi_connected = wifi_connected;

        bool tcp_online = tcp_interface && tcp_interface->online();
        bool lora_online = lora_interface && lora_interface->online();

        // The boot-time LXST announce can run before the asynchronous TCP
        // client reaches ONLINE. Re-announce both destinations on every TCP
        // offline->online edge so peers that can exchange LXMF messages also
        // receive a routable lxst.telephony path without waiting for the
        // periodic announce interval.
        if (tcp_online && !last_tcp_online && !nomad_busy) {
            announce_reachable_destinations();
        }

        // Check if status changed
        if (tcp_online != last_tcp_online || lora_online != last_lora_online) {
            last_tcp_online = tcp_online;
            last_lora_online = lora_online;

            String status_str;
            if (tcp_online && lora_online) {
                status_str = "TCP+LoRa";
            } else if (tcp_online) {
                status_str = "TCP: " + app_settings.tcp_host;
            } else if (lora_online) {
                status_str = "LoRa";
            }

            if (ui_manager) {
                ui_manager->set_rns_status(tcp_online || lora_online, status_str);
            }

            if (!tcp_online && !lora_online) {
                WARNING("All RNS interfaces offline");
            }
        }

        // Update BLE peer info on status screen (every 3 seconds)
        static uint32_t last_ble_update = 0;
        if (millis() - last_ble_update > 3000) {
            last_ble_update = millis();
            if (ble_interface_impl && ui_manager && ui_manager->get_status_screen()) {
                BLEInterface::PeerSummary peers[BLEInterface::MAX_PEER_SUMMARIES];
                size_t count = ble_interface_impl->getConnectedPeerSummaries(peers, BLEInterface::MAX_PEER_SUMMARIES);

                // Cast is safe - both structs have identical memory layout
                ui_manager->get_status_screen()->set_ble_info(
                    reinterpret_cast<UI::LXMF::StatusScreen::BLEPeerInfo*>(peers), count);
            }
        }
    }

    // Read GPS data continuously (TinyGPSPlus needs constant feeding)
    while (GPSSerial.available() > 0) {
        gps.encode(GPSSerial.read());
        track_gps_date_stability();
    }

    // Async GPS time sync retry. We dropped the synchronous 15s wait
    // from boot — instead, retry every 30s here until sync succeeds.
    // This also gives a path to catch fixes that arrive after boot
    // (warm starts, stationary cold starts, etc).
    static uint32_t _gps_sync_last_attempt = 0;
    if (!gps_time_synced
            && app_settings.gps_time_sync
            && millis() - _gps_sync_last_attempt > 30000) {
        _gps_sync_last_attempt = millis();
        // Non-blocking: sets the clock iff the current fix already passes the
        // quality+stability gate inside sync_time_from_gps. Retries every 30s until
        // a trustworthy fix lands (e.g. after moving to a window), then stops.
        sync_time_from_gps(0);
    }

    // Screen timeout handling
    LOOP_STEP(10);  // Screen timeout
    if (app_settings.screen_timeout > 0) {  // 0 = never timeout
        uint32_t inactive_ms;
        {
            LVGL_LOCK();
            inactive_ms = lv_disp_get_inactive_time(NULL);
        }
        uint32_t timeout_ms = app_settings.screen_timeout * 1000;

        if (!screen_off && inactive_ms > timeout_ms) {
            // Screen has been inactive long enough - turn off backlight
            saved_brightness = app_settings.brightness;
            ledcWrite(0, 0);  // Turn off backlight (channel 0)
            screen_off = true;
            screen_off_time = millis();
            DEBUG("Screen timeout - backlight off");
        }
        else if (screen_off && inactive_ms < (millis() - screen_off_time)) {
            // Activity detected since screen turned off - wake immediately
            ledcWrite(0, saved_brightness);
            screen_off = false;
            DEBUG("Activity detected - backlight on");
        }
    }

    // Keyboard backlight timeout handling
    if (app_settings.keyboard_light) {
        uint32_t key_time = Keyboard::get_last_key_time();
        if (key_time > 0 && key_time > last_keypress_time) {
            // New key detected
            last_keypress_time = key_time;
            if (!kb_light_on) {
                Keyboard::backlight_on();
                kb_light_on = true;
            }
        }

        // Check for timeout
        if (kb_light_on && (millis() - last_keypress_time > KB_LIGHT_TIMEOUT_MS)) {
            Keyboard::backlight_off();
            kb_light_on = false;
        }
    } else {
        // Ensure light is off when setting disabled
        if (kb_light_on) {
            Keyboard::backlight_off();
            kb_light_on = false;
        }
    }

    // Periodic heap/UDP diagnostics are restricted to test firmware.
#ifdef PYXIS_TEST_HOOKS
    static uint32_t last_heap_check = 0;
    static uint32_t last_free_heap = 0;
    static uint32_t last_table_check = 0;
    if (millis() - last_heap_check > 5000) {
        last_heap_check = millis();
        uint32_t free_heap = ESP.getFreeHeap();
        uint32_t min_heap = ESP.getMinFreeHeap();
        uint32_t max_block = ESP.getMaxAllocHeap();
        int32_t delta = (last_free_heap > 0) ? ((int32_t)free_heap - (int32_t)last_free_heap) : 0;
        uint32_t stack_hwm = RNS::Instrumentation::stackHighWaterMarkBytes(nullptr);

        {
            char diag[192];
            int n = snprintf(diag, sizeof(diag),
                "[HEAP] free=%u min=%u max_block=%u delta=%+d stack_hwm_bytes=%u step=%u",
                free_heap, min_heap, max_block, delta, stack_hwm, (unsigned)loop_step);
            Serial.println(diag);
            udp_send(diag, n);
        }
        // PSRAM diagnostics
        uint32_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        uint32_t psram_total = ESP.getPsramSize();
        uint32_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        uint32_t internal_max_block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        {
            char diag[128];
            int n = snprintf(diag, sizeof(diag),
                "[PSRAM] free=%u/%u  [INTERNAL] free=%u max_block=%u",
                psram_free, psram_total, internal_free, internal_max_block);
            Serial.println(diag);
            udp_send(diag, n);
        }
        Serial.flush();

        // Threshold warnings
        if (free_heap < 20000) {
            {
                const char* crit = "[HEAP] CRITICAL: Free heap below 20KB!";
                Serial.println(crit);
                udp_send(crit, strlen(crit));
            }
            // Print Transport table sizes for debugging.
            //
            // Vanilla upstream microReticulum @ 0.3.0 doesn't expose the
            // *_count() getter family the fork added. The fork's commit
            // 4d6f0b9 (PSRAM/TLSF allocator) replaced these with allocator-
            // stats getters, but pyxis hasn't been ported to those yet.
            //
            // Drop the diagnostic for now — it's a developer-debugging tool,
            // not load-bearing for runtime behavior. To restore: either (a)
            // upstream PR adding the *_count getters back to Transport, or
            // (b) port the diagnostic to use Reticulum::get_path_table().size()
            // and friends, plus heap-stats from the new allocator.
            //
            // Tracked in pyxis_microReticulum_graft_spike_findings.md.
            {
                const char* note = "[TABLES] (size diagnostics disabled — see graft notes)";
                Serial.println(note);
                udp_send(note, strlen(note));
            }
        } else if (free_heap < 50000) {
            const char* warn = "[HEAP] WARNING: Free heap below 50KB";
            Serial.println(warn);
            udp_send(warn, strlen(warn));
        }

        // Fragmentation warning (large gap between free heap and max allocatable block)
        if (max_block < free_heap / 2) {
            char frag[96];
            int n = snprintf(frag, sizeof(frag),
                "[HEAP] WARNING: Fragmentation detected (max_block=%u, free=%u)",
                max_block, free_heap);
            Serial.println(frag);
            udp_send(frag, n);
        }

        // Periodic table diagnostics — disabled post-graft. Same reason as
        // the in-CRITICAL-heap [TABLES] block above: vanilla upstream
        // microReticulum @ 0.3.0 doesn't expose Identity::*_count or
        // Transport::*_count getters. Restore by porting to upstream's
        // get_path_table().size() etc., or PR the getters back upstream.
        (void)last_table_check;

        last_free_heap = free_heap;
    }
#endif

    // Small delay to prevent tight loop
    delay(5);
}
