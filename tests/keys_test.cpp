#include "test.h"
#include "common/keys.h"
#include <string>

using dtvr::textToVk;
using dtvr::vkToText;

TEST(keys_function_keys_round_trip) {
    for (int n = 1; n <= 24; n++) {
        const int vk = VK_F1 + n - 1;
        CHECK(vkToText(vk) == "F" + std::to_string(n));
        CHECK(textToVk(vkToText(vk).c_str(), -1) == vk);
    }
}

TEST(keys_letters_digits_numpad_round_trip) {
    for (int vk = 'A'; vk <= 'Z'; vk++) {
        CHECK(textToVk(vkToText(vk).c_str(), -1) == vk);
    }
    for (int vk = '0'; vk <= '9'; vk++) {
        CHECK(textToVk(vkToText(vk).c_str(), -1) == vk);
    }
    for (int d = 0; d <= 9; d++) {
        CHECK(vkToText(VK_NUMPAD0 + d) == "Num" + std::to_string(d));
        CHECK(textToVk(vkToText(VK_NUMPAD0 + d).c_str(), -1) == VK_NUMPAD0 + d);
    }
}

TEST(keys_other_keys_use_hex) {
    CHECK(vkToText(0xDC) == "0xDC");
    CHECK(textToVk("0xDC", -1) == 0xDC);
    CHECK(vkToText(VK_SNAPSHOT) == "0x2C");
    CHECK(textToVk("0x2C", -1) == VK_SNAPSHOT);
    CHECK(textToVk("0xB3", -1) == VK_MEDIA_PLAY_PAUSE);
}

TEST(keys_none_means_unbound) {
    CHECK(vkToText(0) == "none");
    CHECK(textToVk("none", -1) == 0);
    CHECK(textToVk("NONE", -1) == 0);
}

TEST(keys_lenient_input) {
    CHECK(textToVk("  f7", -1) == VK_F7);
    CHECK(textToVk("a", -1) == 'A');
    CHECK(textToVk("num3", -1) == VK_NUMPAD3);
}

TEST(keys_bad_input_gives_default) {
    CHECK(textToVk("", 42) == 42);
    CHECK(textToVk("   ", 42) == 42);
    CHECK(textToVk("hello", 42) == 42);
    CHECK(textToVk("F25", 42) == 42);
    CHECK(textToVk("300", 42) == 42);
}
