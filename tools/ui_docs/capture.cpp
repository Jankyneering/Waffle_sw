// Include the real implementation so this translation unit uses the firmware's
// actual menu arrays and counts, not copied capture metadata.
#include "../../waffle_platformio/lib/UIHandler/UIHandler.cpp"

#include <cctype>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr int kWidth = 128;
constexpr int kHeight = 64;
constexpr size_t kFramebufferSize = kWidth * kHeight / 8;
constexpr long kExampleTimestamp = 1735689600;  // 2025-01-01 00:00:00 UTC

// Navigation indices describe button positions; root/settings/options labels
// and their loop bounds come from the included firmware implementation.
constexpr int kRootMessagesIndex = 0;
constexpr int kRootSettingsIndex = 1;
constexpr int kRootNetworkIndex = 2;
constexpr int kRootAboutIndex = MENU_COUNT - 2;
constexpr int kSettingsRicsIndex = 0;
constexpr int kSettingsEraseIndex = SETTINGS_COUNT - 4;
constexpr int kSettingsFactoryIndex = SETTINGS_COUNT - 3;
constexpr int kSettingsAboutIndex = SETTINGS_COUNT - 2;
constexpr int kMessageOptionsDeleteIndex = MSG_OPTIONS_COUNT - 2;

const char *kMessageTexts[] = {
    "EXAMPLE MESSAGE: Alpha meeting moved to Room 42 at 09:30. Bring the printed agenda and confirm attendance with the example coordinator.",
    "EXAMPLE MESSAGE: Beta maintenance window starts at midnight.",
    "EXAMPLE MESSAGE: Numeric RIC 777 notification.",
    "EXAMPLE MESSAGE: Delta training starts Monday.",
    "EXAMPLE MESSAGE: Final example notification.",
};

const char *kMessagePreviews[] = {
    "EXAMPLE: Alpha meeting moved to Room 42",
    "EXAMPLE: Beta maintenance at midnight",
    "EXAMPLE: Numeric RIC 777 notification",
    "EXAMPLE: Delta training Monday",
    "EXAMPLE: Final example notification",
};

std::string jsonEscape(const std::string &value) {
    std::string output;
    for (unsigned char c : value) {
        switch (c) {
        case '"': output += "\\\""; break;
        case '\\': output += "\\\\"; break;
        case '\n': output += "\\n"; break;
        case '\r': output += "\\r"; break;
        case '\t': output += "\\t"; break;
        default:
            if (c < 0x20) {
                char buffer[7];
                snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                output += buffer;
            } else {
                output += static_cast<char>(c);
            }
        }
    }
    return output;
}

std::string slugify(const char *label) {
    std::string slug;
    bool separator = false;
    for (const unsigned char *cursor = reinterpret_cast<const unsigned char *>(label);
         *cursor != 0; ++cursor) {
        if (std::isalnum(*cursor)) {
            if (separator && !slug.empty()) slug += '_';
            separator = false;
            slug += static_cast<char>(std::tolower(*cursor));
        } else {
            separator = true;
        }
    }
    return slug;
}

std::string captureId(const std::string &prefix, int index, const char *label) {
    return prefix + (index < 10 ? "0" : "") + std::to_string(index) +
           "_" + slugify(label);
}

struct MenuRef {
    const char *group;
    int index;
    const char *label;
};

std::string rootPath(int index) {
    return std::string("Idle > Menu > ") + MENU_ITEMS[index];
}

std::string settingsPath(int index) {
    return rootPath(kRootSettingsIndex) + " > " + SETTINGS_ITEMS[index];
}

std::string messagesPath() {
    return rootPath(kRootMessagesIndex);
}

std::string messagePath(int index) {
    return messagesPath() + " > Example message " + std::to_string(index + 1);
}

std::string messageOptionsPath(int index) {
    return messagePath(0) + " > Options > " + MSG_OPTIONS[index];
}

void writeMenuJson(std::ofstream &output, const char *name,
                   const char *const *items, int count, bool trailingComma) {
    output << "\"" << name << "\":{\"count\":" << count << ",\"items\":[";
    for (int i = 0; i < count; ++i) {
        if (i != 0) output << ',';
        output << "\"" << jsonEscape(items[i]) << "\"";
    }
    output << "]}" << (trailingComma ? "," : "");
}

void writeFirmwareMenus(const std::string &buildDir) {
    std::ofstream output(buildDir + "/firmware_menus.json");
    output << '{';
    writeMenuJson(output, "root", MENU_ITEMS, MENU_COUNT, true);
    writeMenuJson(output, "settings", SETTINGS_ITEMS, SETTINGS_COUNT, true);
    writeMenuJson(output, "message_options", MSG_OPTIONS, MSG_OPTIONS_COUNT, false);
    output << "}\n";
    if (!output) throw std::runtime_error("Cannot write firmware_menus.json");
}

std::string stateName(UIState state) {
    switch (state) {
    case UI_STATE_IDLE: return "IDLE";
    case UI_STATE_MENU: return "MENU";
    case UI_STATE_MESSAGES: return "MESSAGES";
    case UI_STATE_MESSAGE_DETAIL: return "MESSAGE_DETAIL";
    case UI_STATE_MESSAGE_OPTIONS: return "MESSAGE_OPTIONS";
    case UI_STATE_MARK_READ: return "MARK_READ";
    case UI_STATE_CONFIRM_DELETE: return "CONFIRM_DELETE";
    case UI_STATE_SETTINGS: return "SETTINGS";
    case UI_STATE_SET_CALLSIGN: return "SET_CALLSIGN";
    case UI_STATE_SET_RICS: return "SET_RICS";
    case UI_STATE_CONFIRM_ERASE: return "CONFIRM_ERASE";
    case UI_STATE_CONFIRM_FACTORY: return "CONFIRM_FACTORY";
    case UI_STATE_NETWORK: return "NETWORK";
    case UI_STATE_ABOUT: return "ABOUT";
    case UI_STATE_POPUP_MESSAGE: return "POPUP_MESSAGE";
    }
    throw std::runtime_error("Unknown UIState");
}

const char *buttonName(UIButton button) {
    switch (button) {
    case UI_BTN_NONE: return "NONE";
    case UI_BTN_UP: return "UP";
    case UI_BTN_OK: return "OK";
    case UI_BTN_DOWN: return "DOWN";
    }
    throw std::runtime_error("Unknown UIButton");
}

class CaptureWriter {
public:
    explicit CaptureWriter(const std::string &buildDir)
        : buildDir_(buildDir), metadata_(buildDir + "/captures.jsonl") {
        if (!metadata_) throw std::runtime_error("Cannot write captures.jsonl");
    }

    void write(UIHandler &ui, const std::string &id, const std::string &path,
               const std::string &expectedState, const std::string &fixture,
               const std::vector<std::string> &navigation,
               const std::string &stateOverride = "",
               const MenuRef *menu = nullptr) {
        const std::string actualState = stateOverride.empty()
            ? stateName(ui.getState()) : stateOverride;
        if (actualState != expectedState) {
            throw std::runtime_error(id + ": expected " + expectedState +
                                     ", got " + actualState);
        }
        if (ui.getFramebufferSize() != kFramebufferSize ||
            ui.getFramebuffer() == nullptr) {
            throw std::runtime_error(id + ": unexpected framebuffer dimensions");
        }

        const std::string filename = id + ".fb";
        std::ofstream frame(buildDir_ + "/" + filename, std::ios::binary);
        frame.write(reinterpret_cast<const char *>(ui.getFramebuffer()),
                    static_cast<std::streamsize>(ui.getFramebufferSize()));
        if (!frame) throw std::runtime_error(id + ": cannot write framebuffer");
        frame.close();

        metadata_ << "{\"id\":\"" << jsonEscape(id)
                  << "\",\"state\":\"" << jsonEscape(actualState)
                  << "\",\"menu_path\":\"" << jsonEscape(path)
                  << "\",\"fixture\":\"" << jsonEscape(fixture)
                  << "\",\"navigation\":[";
        for (size_t i = 0; i < navigation.size(); ++i) {
            if (i != 0) metadata_ << ',';
            metadata_ << "\"" << jsonEscape(navigation[i]) << "\"";
        }
        metadata_ << ']';
        if (menu != nullptr) {
            metadata_ << ",\"capture_group\":\"" << jsonEscape(menu->group)
                      << "\",\"menu_index\":" << menu->index
                      << ",\"menu_label\":\"" << jsonEscape(menu->label) << '"';
        }
        metadata_ << ",\"framebuffer\":{\"file\":\"" << filename
                  << "\",\"width\":" << kWidth << ",\"height\":" << kHeight
                  << ",\"size\":" << kFramebufferSize << "}}\n";
        ++count_;
    }

    int count() const { return count_; }

private:
    std::string buildDir_;
    std::ofstream metadata_;
    int count_ = 0;
};

class Scenario {
public:
    Scenario(CaptureWriter &writer, bool empty = false)
        : writer_(writer), ui_(11, 12, 18, 21, 16, 17),
          fixture_(empty ? "empty" : "example") {
        strncpy(callsign_, "EXAMPLE", sizeof(callsign_) - 1);
        callsign_[sizeof(callsign_) - 1] = 0;
        if (ui_.init(callsign_, "UI_DOCS", "host-render", ESP_LOG_NONE) != 0) {
            throw std::runtime_error("UIHandler::init failed");
        }
        ui_.setXTIME(false);  // Disable wall-clock rendering for reproducibility.
        ui_.setRSSI(-92);
        ui_.setWifiState(0);
        ui_.setWifiEnabled(false);
        ui_.setWifiRfMode(UI_WIFI_RF_MODE_RF_ONLY);
        ui_.setWifiRSSI(-180);
        applyFixture(empty);
    }

    void press(UIButton button) {
        navigation_.push_back(buttonName(button));
        ui_.handleButton(button);
        servicePendingAction();
        redraw();
    }

    void redraw() {
        ui_.redraw();
        ui_.getRedrawFlag();
    }

    void advanceMilliseconds(int64_t milliseconds) {
        host_esp_timer_advance_ms(milliseconds);
        ui_.getRedrawFlag();
    }

    void showPopup(const char *message, int index) {
        ui_.showMessagePopup(message, index);
    }

    void splash() {
        ui_.splashScreen(true);
    }

    void blank() {
        ui_.blankScreen();
    }

    void capture(const std::string &id, const std::string &path,
                 const std::string &expectedState, const MenuRef *menu = nullptr) {
        redraw();
        writer_.write(ui_, id, path, expectedState, fixture_, navigation_, "", menu);
    }

    void captureWithoutRedraw(const std::string &id, const std::string &path,
                              const std::string &expectedState) {
        writer_.write(ui_, id, path, expectedState, fixture_, navigation_,
                      expectedState);
    }

private:
    void applyFixture(bool empty) {
        ui_.setNetworkStatus(callsign_, empty ? "Waffle" : "Pager",
                             empty ? "" : "Example Repeater Network", 8);
        if (empty) {
            ui_.setMessageCount(0);
            ui_.setUnreadCount(0);
            ui_.setLastMessagePreview(nullptr);
            ui_.setRicCount(0);
            return;
        }

        constexpr int messageCount = 5;
        const int addresses[messageCount] = {1234567, 7654321, 777, 42, 999};
        const int rssi[messageCount] = {-81, -103, -1, -140, -65};
        const bool read[messageCount] = {false, true, false, true, false};
        const char *comments[messageCount] = {
            "Example Alpha", "Example Beta", "", "Example Delta", ""
        };
        ui_.setMessageCount(messageCount);
        for (int i = 0; i < messageCount; ++i) {
            ui_.setMessageSummary(i, read[i], addresses[i], rssi[i], comments[i],
                                  kMessagePreviews[i], kExampleTimestamp);
        }
        ui_.setUnreadCount(3);
        ui_.setLastMessagePreview(kMessagePreviews[0]);

        constexpr int ricCount = 5;
        const int ricAddresses[ricCount] = {1234567, 7654321, 42, 999, 2025};
        const char *ricComments[ricCount] = {
            "Example RIC one", "Example RIC two", "Example RIC three",
            "Example RIC four", "Example RIC five"
        };
        ui_.setRicCount(ricCount);
        for (int i = 0; i < ricCount; ++i) {
            ui_.setRicSummary(i, ricAddresses[i], i % 2 == 0, ricComments[i]);
        }
    }

    void servicePendingAction() {
        int index = -1;
        const int action = ui_.getPendingAction(&index);
        if (action == 100) {  // UIHandler's public load-message request.
            if (index < 0 || index >= 5) {
                throw std::runtime_error("Invalid example message index");
            }
            // This is the main.cpp integration handoff, not replacement UI logic.
            ui_.displayMessage(kMessageTexts[index], kExampleTimestamp);
        }
        // Other pending actions model hardware/settings changes and need no draw.
    }

    CaptureWriter &writer_;
    char callsign_[32] = {};
    UIHandler ui_;
    std::string fixture_;
    std::vector<std::string> navigation_;
};

void openRoot(Scenario &scenario) {
    scenario.press(UI_BTN_OK);
}

void selectRoot(Scenario &scenario, int selected) {
    openRoot(scenario);
    for (int i = 0; i < selected; ++i) scenario.press(UI_BTN_DOWN);
}

void openSettings(Scenario &scenario) {
    selectRoot(scenario, kRootSettingsIndex);
    scenario.press(UI_BTN_OK);
}

void openMessages(Scenario &scenario) {
    selectRoot(scenario, kRootMessagesIndex);
    scenario.press(UI_BTN_OK);
}

void selectSettings(Scenario &scenario, int selected) {
    openSettings(scenario);
    for (int i = 0; i < selected; ++i) scenario.press(UI_BTN_DOWN);
}

std::unique_ptr<Scenario> makeDetail(CaptureWriter &writer, int selected = 0) {
    auto scenario = std::make_unique<Scenario>(writer);
    openMessages(*scenario);
    for (int i = 0; i < selected; ++i) scenario->press(UI_BTN_DOWN);
    scenario->press(UI_BTN_OK);
    return scenario;
}

void captureStartupAndIdle(CaptureWriter &writer) {
    {
        Scenario scenario(writer);
        scenario.splash();
        scenario.captureWithoutRedraw("splash", "Startup > Splash", "SPLASH");
    }
    {
        Scenario scenario(writer);
        scenario.blank();
        scenario.captureWithoutRedraw("blank", "Display > Blank", "BLANK");
    }
    {
        Scenario scenario(writer, true);
        scenario.capture("idle_empty", "Idle > No messages", "IDLE");
    }
    {
        Scenario scenario(writer);
        scenario.capture("idle_example", "Idle > Example unread message", "IDLE");
    }
    {
        Scenario scenario(writer);
        for (int i = 0; i < 8; ++i) scenario.advanceMilliseconds(300);
        scenario.capture("idle_status_scrolled", "Idle > Scrolled identity ticker", "IDLE");
    }
}

void captureRootAndAbout(CaptureWriter &writer) {
    Scenario scenario(writer);
    openRoot(scenario);
    for (int i = 0; i < MENU_COUNT; ++i) {
        const MenuRef menu{"root", i, MENU_ITEMS[i]};
        scenario.capture(captureId("root_", i, MENU_ITEMS[i]), rootPath(i),
                         "MENU", &menu);
        if (i + 1 < MENU_COUNT) scenario.press(UI_BTN_DOWN);
    }
    {
        Scenario network(writer);
        selectRoot(network, kRootNetworkIndex);
        network.press(UI_BTN_OK);
        network.capture("network_initial", rootPath(kRootNetworkIndex) + " > Initial", "NETWORK");
        for (int i = 0; i < 5; ++i) network.advanceMilliseconds(200);
        network.capture("network_scrolled", rootPath(kRootNetworkIndex) + " > Scrolled", "NETWORK");
    }
    {
        Scenario about(writer);
        selectRoot(about, kRootAboutIndex);
        about.press(UI_BTN_OK);
        about.capture("about_from_root", rootPath(kRootAboutIndex), "ABOUT");
    }
    {
        Scenario about(writer);
        selectSettings(about, kSettingsAboutIndex);
        about.press(UI_BTN_OK);
        about.capture("about_from_settings", settingsPath(kSettingsAboutIndex), "ABOUT");
    }
}

void captureMessages(CaptureWriter &writer) {
    {
        Scenario scenario(writer, true);
        openMessages(scenario);
        scenario.capture("messages_empty", messagesPath() + " > Empty", "MESSAGES");
    }
    {
        Scenario scenario(writer);
        openMessages(scenario);
        for (int i = 0; i <= 5; ++i) {
            const std::string label = i == 5
                ? "Back" : "Example message " + std::to_string(i + 1);
            scenario.capture("messages_0" + std::to_string(i),
                             messagesPath() + " > " + label, "MESSAGES");
            if (i != 5) scenario.press(UI_BTN_DOWN);
        }
    }
    {
        auto scenario = makeDetail(writer);
        scenario->capture("message_detail_initial", messagePath(0) + " > Detail",
                          "MESSAGE_DETAIL");
        scenario->press(UI_BTN_DOWN);
        scenario->capture("message_detail_scrolled",
                          messagePath(0) + " > Detail > Scrolled", "MESSAGE_DETAIL");
        for (int i = 0; i < 32; ++i) scenario->press(UI_BTN_DOWN);
        scenario->capture("message_detail_back",
                          messagePath(0) + " > Detail > Back", "MESSAGE_DETAIL");
    }
    {
        auto scenario = makeDetail(writer);
        scenario->press(UI_BTN_OK);
        for (int i = 0; i < MSG_OPTIONS_COUNT; ++i) {
            const MenuRef menu{"message_options", i, MSG_OPTIONS[i]};
            scenario->capture(captureId("message_options_", i, MSG_OPTIONS[i]),
                              messageOptionsPath(i), "MESSAGE_OPTIONS", &menu);
            if (i + 1 < MSG_OPTIONS_COUNT) scenario->press(UI_BTN_DOWN);
        }
    }
    {
        auto scenario = makeDetail(writer);
        scenario->press(UI_BTN_OK);
        for (int i = 0; i < kMessageOptionsDeleteIndex; ++i) {
            scenario->press(UI_BTN_DOWN);
        }
        scenario->press(UI_BTN_OK);
        scenario->capture("confirm_delete_no",
                          messageOptionsPath(kMessageOptionsDeleteIndex) + " > No",
                          "CONFIRM_DELETE");
        scenario->press(UI_BTN_UP);
        scenario->capture("confirm_delete_yes",
                          messageOptionsPath(kMessageOptionsDeleteIndex) + " > Yes",
                          "CONFIRM_DELETE");
    }
}

void capturePopupAndMarkRead(CaptureWriter &writer) {
    Scenario scenario(writer);
    scenario.showPopup(kMessageTexts[0], 0);
    scenario.capture("popup_message", "Idle > New message popup", "POPUP_MESSAGE");
    scenario.press(UI_BTN_OK);
    scenario.capture("mark_read_yes",
                     std::string("Idle > New message popup > ") + MSG_OPTIONS[0] + " > Yes",
                     "MARK_READ");
    scenario.press(UI_BTN_DOWN);
    scenario.capture("mark_read_no",
                     std::string("Idle > New message popup > ") + MSG_OPTIONS[0] + " > No",
                     "MARK_READ");
}

void captureSettings(CaptureWriter &writer) {
    {
        Scenario scenario(writer);
        openSettings(scenario);
        for (int i = 0; i < SETTINGS_COUNT; ++i) {
            const MenuRef menu{"settings", i, SETTINGS_ITEMS[i]};
            scenario.capture(captureId("settings_", i, SETTINGS_ITEMS[i]),
                             settingsPath(i), "SETTINGS", &menu);
            if (i + 1 < SETTINGS_COUNT) scenario.press(UI_BTN_DOWN);
        }
    }
    for (int i = 1; i < kSettingsEraseIndex; ++i) {
        Scenario scenario(writer);
        selectSettings(scenario, i);
        scenario.press(UI_BTN_OK);
        scenario.capture(captureId("settings_", i, SETTINGS_ITEMS[i]) + "_changed",
                         settingsPath(i) + " > Changed", "SETTINGS");
    }
    {
        Scenario scenario(writer);
        selectSettings(scenario, 1);
        const char *modeIds[] = {
            "settings_mode_auto", "settings_mode_wifi_rf",
            "settings_mode_wifi_only", "settings_mode_rf_only"
        };
        const char *modeLabels[] = {"Auto", "WiFi+RF", "WiFi only", "RF only"};
        for (int i = 0; i < UI_WIFI_RF_MODE_COUNT; ++i) {
            scenario.press(UI_BTN_OK);
            scenario.capture(modeIds[i], settingsPath(1) + " > " + modeLabels[i], "SETTINGS");
        }
    }
    {
        Scenario scenario(writer);
        selectSettings(scenario, kSettingsEraseIndex);
        scenario.press(UI_BTN_OK);
        scenario.capture("confirm_erase_no",
                         settingsPath(kSettingsEraseIndex) + " > No", "CONFIRM_ERASE");
        scenario.press(UI_BTN_UP);
        scenario.capture("confirm_erase_yes",
                         settingsPath(kSettingsEraseIndex) + " > Yes", "CONFIRM_ERASE");
    }
    {
        Scenario scenario(writer);
        selectSettings(scenario, kSettingsFactoryIndex);
        scenario.press(UI_BTN_OK);
        scenario.capture("confirm_factory_no",
                         settingsPath(kSettingsFactoryIndex) + " > No", "CONFIRM_FACTORY");
        scenario.press(UI_BTN_UP);
        scenario.capture("confirm_factory_yes",
                         settingsPath(kSettingsFactoryIndex) + " > Yes", "CONFIRM_FACTORY");
    }
}

void captureRics(CaptureWriter &writer) {
    {
        Scenario scenario(writer, true);
        selectSettings(scenario, kSettingsRicsIndex);
        scenario.press(UI_BTN_OK);
        scenario.capture("rics_empty", settingsPath(kSettingsRicsIndex) + " > Empty",
                         "SET_RICS");
    }
    {
        Scenario scenario(writer);
        selectSettings(scenario, kSettingsRicsIndex);
        scenario.press(UI_BTN_OK);
        for (int i = 0; i <= 5; ++i) {
            const std::string label = i == 5
                ? "Back" : "Example RIC " + std::to_string(i + 1);
            scenario.capture("rics_0" + std::to_string(i),
                             settingsPath(kSettingsRicsIndex) + " > " + label,
                             "SET_RICS");
            if (i != 5) scenario.press(UI_BTN_DOWN);
        }
    }
}

}  // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "usage: capture BUILD_DIR\n";
        return 2;
    }
    try {
        setenv("TZ", "UTC", 1);
        tzset();
        writeFirmwareMenus(argv[1]);
        CaptureWriter writer(argv[1]);
        captureStartupAndIdle(writer);
        captureRootAndAbout(writer);
        captureMessages(writer);
        capturePopupAndMarkRead(writer);
        captureSettings(writer);
        captureRics(writer);
        std::cout << "Captured " << writer.count()
                  << " real UIHandler framebuffers\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "capture failed: " << error.what() << '\n';
        return 1;
    }
}
