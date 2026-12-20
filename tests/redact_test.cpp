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
