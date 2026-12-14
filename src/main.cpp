
#include <Arduino.h>  // Core Arduino functions (setup, loop, delay, Serial)
#include <Wire.h>     // Lets the ESP32 talk over I2C (two wires) to helper chips

#include <map>

#include "internals/audio/audio.h"              // Audio codec (ES8311) and speaker
#include "internals/buttons/buttons.h"          // Onboard buttons (BOOT & PWR)
#include "internals/display/display.h"          // Hardware pin definitions (private to this file)
#include "internals/mic/mic.h"                  // Microphone (ES8311 ADC)
#include "internals/pmu/pmu.h"                  // Power Management Unit (PMU) header
#include "internals/ssd/ssd.h"                  // MicroSD card and setup variables
#include "internals/touch/touch.h"              // FT3168 capacitive touch & swipe gestures
#include "internals/wifi/wifi_scan.h"           // WiFi scanning routines
#include "libraries/graphics/graphics.h"        // Graphics definitions
#include "libraries/sftp/sftp.h"                // SFTP server over WiFi + mDNS (pix.local)
#include "libraries/webtime/webtime.h"          // NTP clock synchronization
#include "llm/geminilive.h"                     // Google Gemini Live API (wss://)
#include "pix/pix.h"                            // Pix agent system prompt
#include "tools/calendar/calendar.h"            // Google Calendar tools (list_events / create_event / update_event / freebusy_query)
#include "tools/email/email.h"                  // Gmail IMAP tools (read_latest_emails / read_email / mark_email_as_read)
#include "tools/images/images.h"                // Nano Banana image generation & editing tools
#include "tools/memory/memory_tools.h"          // Persistent memory tools (read_memory / write_memory)
#include "tools/notes/notes.h"                  // Persistent notes tools (read_note / list_notes / write_note)
#include "tools/notifications/notifications.h"  // Notifications watchdog & tools (read/remove/clear)
#include "tools/reminders/reminders.h"          // Reminders tools (add/remove/list)
#include "tools/timers/timers.h"                // Timers tools (add/remove/list)
#include "ui/boot_sequence/ui_boot_sequence.h"  // Boot sequence UI
#include "ui/face/ui_face.h"                    // Pixel eyes & sound-wave mouth UI

bool initialized = false;
String WIFI_SSID = String("");
String WIFI_PASSWORD = String("");
String TIMEZONE = String("");
String GEMINI_API_KEY = String("");
String GEMINI_LIVE_MODEL = String("");
String GEMINI_LIVE_VOICE = String("");
String GEMINI_IMAGE_MODEL = String("");
String GMAIL_EMAIL = String("");
String GMAIL_APP_PASSWORD = String("");
String GCAL_CLIENT_ID = String("");
String GCAL_CLIENT_SECRET = String("");
String GCAL_REFRESH_TOKEN = String("");
String GCAL_CALENDAR_ID = String("");
String SFTP_USERNAME = String("");
String SFTP_PASSWORD = String("");

std::map<String, String> setup_vars;

void setup() {
    // Start USB Serial communication so you can print debug text to your PC
    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);  // Never block when Serial Monitor is closed

    // --- Start I2C communication
    Wire.begin(I2C_SDA, I2C_SCL);

    delay(200);  // Wait for power stabilization

    // --- INITIALIZE THE DISPLAY HARDWARE ---
    display_init();

    // --- INITIALIZE THE POWER MANAGEMENT UNIT ---
    pmu_init();

    // --- INITIALIZE THE GRAPHICS ---
    graphics_init();

    UIBootSequence boot(screen);

    boot.hello();
    delay(1000);

    boot.step("Display init", true);
    delay(500);
    boot.step("Initializing PMU", true);
    delay(500);
    boot.step("Initializing Graphics", true);
    delay(500);

    // --- INITIALIZE AUDIO ---
    bool audio_ok = audio_init();
    boot.step("Initializing Audio", audio_ok);
    if (audio_ok) {
        audio_beep(1200, 250);
    }
    delay(300);

    // --- INITIALIZE MICROPHONE ---
    bool mic_ok = mic_init();
    boot.step("Initializing Microphone", mic_ok);
    delay(300);

    // --- INITIALIZE BUTTONS ---
    bool buttons_ok = buttons_init();
    boot.step("Initializing Buttons", buttons_ok);
    delay(300);

    // --- INITIALIZE TOUCH ---
    bool touch_ok = touch_init();
    boot.step("Initializing Touch", touch_ok);
    delay(300);

    // --- INITIALIZE SSD ---
    bool ssd_ok = ssd_init();
    boot.step("Initializing SSD", ssd_ok);
    delay(500);

    // --- INITIALIZE PERSISTENT MEMORY (/setup/memory.txt) ---
    bool mem_ok = ssd_ok && memory_tools_init();
    boot.step("Initializing Memory", mem_ok);
    delay(300);

    // --- INITIALIZE NOTES (/setup/notes/) ---
    bool notes_ok = ssd_ok && notes_init();
    boot.step("Initializing Notes", notes_ok);
    delay(300);

    // --- INITIALIZE REMINDERS (/reminders/) ---
    bool reminders_ok = ssd_ok && reminders_init();
    boot.step("Initializing Reminders", reminders_ok);
    delay(300);

    // --- INITIALIZE TIMERS (/timers/) ---
    bool timers_ok = ssd_ok && timers_init();
    boot.step("Initializing Timers", timers_ok);
    delay(300);

    // --- INITIALIZE NOTIFICATIONS (/notifications/ + WATCHDOG) ---
    bool notif_ok = ssd_ok && notifications_init();
    boot.step("Initializing Notifications", notif_ok);
    delay(300);

    // --- LOAD SETUP VARIABLES ---
    bool setup_ok = ssd_ok && ssd_read_setup_variables(setup_vars);
    boot.step("Reading setup.txt", setup_ok);
    if (setup_ok) {
        for (const auto& entry : setup_vars) {
            Serial.printf("[Setup] %s = %s\n", entry.first.c_str(), entry.second.c_str());
        }
    }
    delay(500);

    // --- CHECK REQUIRED ENV VARIABLES ---
    bool required_ok = setup_ok && setup_vars["SSID"].length() > 0 && setup_vars["PASSWORD"].length() > 0 &&
                       setup_vars["GEMINI_API_KEY"].length() > 0 && setup_vars["GEMINI_LIVE_MODEL"].length() > 0 &&
                       setup_vars["GEMINI_LIVE_VOICE"].length() > 0;
    boot.step("Checking required env variables", required_ok);
    delay(500);

    WIFI_SSID = setup_vars["SSID"];
    WIFI_PASSWORD = setup_vars["PASSWORD"];
    TIMEZONE = setup_vars["TIMEZONE"];
    GEMINI_API_KEY = setup_vars["GEMINI_API_KEY"];
    GEMINI_LIVE_MODEL = setup_vars["GEMINI_LIVE_MODEL"];
    GEMINI_LIVE_VOICE = setup_vars["GEMINI_LIVE_VOICE"];
    GEMINI_IMAGE_MODEL = setup_vars["GEMINI_IMAGE_MODEL"];
    GMAIL_EMAIL = setup_vars["GMAIL_EMAIL"];
    GMAIL_APP_PASSWORD = setup_vars["GMAIL_APP_PASSWORD"];
    GCAL_CLIENT_ID = setup_vars["GCAL_CLIENT_ID"];
    GCAL_CLIENT_SECRET = setup_vars["GCAL_CLIENT_SECRET"];
    GCAL_REFRESH_TOKEN = setup_vars["GCAL_REFRESH_TOKEN"];
    GCAL_CALENDAR_ID = setup_vars["GCAL_CALENDAR_ID"];

    SFTP_USERNAME = setup_vars["SFTP_USERNAME"];
    SFTP_PASSWORD = setup_vars["SFTP_PASSWORD"];

    // --- INITIALIZE WIFI ---
    boot.step("Initializing WiFi", true);
    wifi_init();
    delay(500);

    // --- CONNECTING TO WIFI ---
    boot.write_message((String("Connecting to ") + WIFI_SSID + "...").c_str());
    bool wifi_ok = wifi_connect(WIFI_SSID, WIFI_PASSWORD);
    boot.step("Connected to WiFi", wifi_ok);
    delay(500);

    // --- SYNCHRONIZE CLOCK (WEBTIME) ---
    bool time_ok = wifi_ok && webtime_init(TIMEZONE);
    boot.step("Initializing WebTime", time_ok);
    if (time_ok) {
        boot.step(("Time: " + webtime_get_formatted()).c_str(), true);
    } else {
        boot.step("Syncing Time", false);
    }
    delay(500);

    // --- INITIALIZE SFTP SERVER (pix.local) ---
    bool sftp_ok = wifi_ok && ssd_ok && sftp_init(SFTP_USERNAME, SFTP_PASSWORD);
    boot.step("Initializing SFTP", sftp_ok);
    delay(300);

    // --- INITIALIZE EMAIL TOOLS (OPTIONAL) ---
    bool email_ok = email_tools_init(GMAIL_EMAIL, GMAIL_APP_PASSWORD);
    if (GMAIL_EMAIL.length() > 0 || GMAIL_APP_PASSWORD.length() > 0) {
        boot.step("Initializing Email", email_ok);
        delay(300);
    }

    // --- INITIALIZE GOOGLE CALENDAR TOOLS (OPTIONAL) ---
    bool cal_ok = calendar_tools_init(GCAL_CLIENT_ID, GCAL_CLIENT_SECRET, GCAL_REFRESH_TOKEN, GCAL_CALENDAR_ID, TIMEZONE);
    if (GCAL_CLIENT_ID.length() > 0 || GCAL_CLIENT_SECRET.length() > 0 || GCAL_REFRESH_TOKEN.length() > 0) {
        boot.step("Initializing Calendar", cal_ok);
        delay(300);
    }

    // --- INITIALIZE NANO BANANA IMAGE TOOLS (OPTIONAL) ---
    bool img_ok = image_tools_init(GEMINI_API_KEY, GEMINI_IMAGE_MODEL);
    if (GEMINI_IMAGE_MODEL.length() > 0) {
        boot.step("Initializing Images", img_ok);
        delay(300);
    }

    // --- INITIALIZE GEMINI LIVE ---
    bool gemini_ok = gemini_live_init(GEMINI_API_KEY, GEMINI_LIVE_MODEL, GEMINI_LIVE_VOICE, PIX_SYSTEM_PROMPT);
    boot.step("Initializing Gemini Live", gemini_ok);
    delay(500);

    // --- CLEAR BOOT SCREEN TO PURE BLACK ---
    lv_obj_clean(screen);
    set_background_color(lv_color_hex(0x000000));

    // --- PIXEL FACE UI WIDGET (EYES + MOUTH) ---
    ui_face_create(screen);

    // --- BUTTON VISUAL FEEDBACK WIDGET ---
    buttons_create_feedback_ui(screen);
}

// =========================================================================
// 8. MAIN LOOP
// =========================================================================

void loop() {
    // Poll button states
    buttons_update();

    // Poll touch swipe gestures (active when an image is displayed)
    touch_update();
    TouchGesture gesture = touch_consume_gesture();
    if (gesture != TOUCH_GESTURE_NONE && ui_face_is_image_shown()) {
        if (gesture == TOUCH_SWIPE_LEFT) {
            show_next_image();
        } else if (gesture == TOUCH_SWIPE_RIGHT) {
            show_prev_image();
        } else if (gesture == TOUCH_SWIPE_UP) {
            hide_image();
        }
    }

    // Gemini Live bidirectional audio & state updater (non-blocking)
    gemini_live_update();

    // Update pixel face blinking eyes & sound-wave mouth animation
    ui_face_update();

    // Update on-screen visual feedback when buttons are pressed
    buttons_update_feedback_ui();

    // Let LVGL do its work: redraw changed pixels, run animations, and check timers
    lv_timer_handler();

    // Pause for 5 milliseconds so the ESP32's background WiFi/system tasks can breathe
    delay(5);
}
