// What the log report hides.
#include <string>
#include "redact.h"
#include "test.h"

TEST(redact_hides_serials_and_user) {
    const std::string in =
        "Driver 'lighthouse' finished adding tracked device with serial number 'LHB-91AD4FAE'\n"
        "Active HMD set to lighthouse.LHR-67164084\n"
        "CustomHeadsetOpenVR: headset id: LHR-67164084\n"
        "Loading config file from C:\\Users\\Laffe\\AppData\\Roaming/CustomHeadset/settings.json\n"
        "file:///C:/Users/laffe/x and C:\\Users\\laffe2\\y and C:\\Users\\Public\\z\n"
        "Quest serial: 1WMHH812345678 ok\n"
        "GPU NVIDIA GeForce RTX 5090, driver 32.0.16.1742, SteamAppId 5275590\n";
    const std::string out = redact::clean(in, {"laffe"});
    CHECK(out.find("91AD4FAE") == std::string::npos);
    CHECK(out.find("67164084") == std::string::npos);
    CHECK(out.find("1WMHH812345678") == std::string::npos);
    CHECK(out.find("lighthouse.<serial ") != std::string::npos);  // the same device keeps the same placeholder
    CHECK(out.find("headset id: <serial 2>") != std::string::npos);
    CHECK(out.find("Active HMD set to lighthouse.<serial 2>") != std::string::npos);
    CHECK(out.find("C:\\Users\\<user>\\AppData") != std::string::npos);
    CHECK(out.find("C:/Users/<user>/x") != std::string::npos);
    CHECK(out.find("Users\\laffe2") != std::string::npos);  // someone else
    CHECK(out.find("Users\\Public") != std::string::npos);
    CHECK(out.find("RTX 5090, driver 32.0.16.1742, SteamAppId 5275590") != std::string::npos);  // hardware stays
    CHECK(redact::clean("serial number 'none' tracked", {}) == "serial number 'none' tracked");  // no digits: not a serial
}

TEST(redact_lighthouse_radio_and_known_serials) {
    const std::string in =
        "lighthouse:     28DE, 2102: s/n 030F1AB2C3-RYB: Valve VR Radio\n"
        "lighthouse: 030F1AB2C3-RYB: Firmware Version 1693638519\n"
        "lighthouse:     28DE, 2300: s/n LHR-AA1B2C3D: Controller\n"
        "lighthouse: RootSerial 0123456789AB\n"
        "Firmware Version 1693638519, 2026-09-02, VID_28DE&PID_2102\n";
    const std::string out = redact::clean(in, {});
    CHECK(out.find("030F1AB2C3") == std::string::npos);
    CHECK(out.find("AA1B2C3D") == std::string::npos);
    CHECK(out.find("0123456789AB") == std::string::npos);
    CHECK(out.find("Firmware Version 1693638519, 2026-09-02, VID_28DE&PID_2102") != std::string::npos);
    // a serial named only in another file is still hidden, under the same number
    std::vector<std::string> known;
    redact::serials("tracked device with serial number 'LHB-11AA22BB'", known);
    redact::serials("serial number 'LHR-33CC44DD'", known);
    CHECK(redact::clean("LHR-33CC44DD tracked, then LHB-11AA22BB", {}, known) == "<serial 2> tracked, then <serial 1>");
}
