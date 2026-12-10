// Network mode rules of a DevKitC-1 build: no W5500, so Wi-Fi only.
// Built with -DCONFIG_LED_PANEL_BOARD_DEVKITC=1 by
// run_network_mode_devkitc_tests.sh.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "clock_board.h"
#include "clock_network.h"
#include "clock_settings.h"

void network_settings_test_reset(void);
void network_settings_test_store_raw(unsigned char value);
unsigned char network_settings_test_read_raw(void);
int network_settings_test_network_mode_write_count(void);

static void fail_at(int line, const char *expression)
{
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expression);
    std::exit(1);
}

#define REQUIRE(expression)                    \
    do {                                       \
        if (!(expression)) {                   \
            fail_at(__LINE__, #expression);    \
        }                                      \
    } while (0)

#define REQUIRE_EQ(actual, expected) REQUIRE((actual) == (expected))

namespace {

int s_save_count = 0;
uint8_t s_last_saved_mode = 0xff;

esp_err_t fake_save(uint8_t mode, void *)
{
    ++s_save_count;
    s_last_saved_mode = mode;
    return ESP_OK;
}

void test_board_has_no_ethernet_or_sd_card()
{
    REQUIRE(!clock_board_has_ethernet());
    REQUIRE(!clock_board_has_sd_card());
}

void test_only_wifi_is_selectable()
{
    REQUIRE(!clock_network_mode_is_valid(CLOCK_NETWORK_MODE_ETHERNET));
    REQUIRE(clock_network_mode_is_valid(CLOCK_NETWORK_MODE_WIFI));
    REQUIRE(!clock_network_mode_is_valid(
        CLOCK_NETWORK_MODE_LEGACY_AUTO_VALUE));
}

void test_cycle_stays_on_wifi()
{
    REQUIRE_EQ(clock_network_next_mode(CLOCK_NETWORK_MODE_WIFI),
               CLOCK_NETWORK_MODE_WIFI);
    REQUIRE_EQ(clock_network_next_mode(CLOCK_NETWORK_MODE_ETHERNET),
               CLOCK_NETWORK_MODE_WIFI);

    clock_network_mode_t new_mode = CLOCK_NETWORK_MODE_ETHERNET;
    REQUIRE_EQ(clock_network_cycle_saved_mode(CLOCK_NETWORK_MODE_WIFI,
                                              fake_save,
                                              nullptr,
                                              &new_mode),
               ESP_OK);
    REQUIRE_EQ(new_mode, CLOCK_NETWORK_MODE_WIFI);
    REQUIRE_EQ(s_last_saved_mode, CLOCK_NETWORK_MODE_WIFI);
}

void test_saved_ethernet_is_ignored_not_erased()
{
    network_settings_test_reset();
    REQUIRE_EQ(clock_settings_save_network_mode(CLOCK_NETWORK_MODE_ETHERNET),
               ESP_ERR_INVALID_ARG);
    REQUIRE_EQ(network_settings_test_network_mode_write_count(), 0);

    network_settings_test_store_raw(CLOCK_NETWORK_MODE_ETHERNET);
    REQUIRE_EQ(clock_settings_load_network_mode(), CLOCK_NETWORK_MODE_WIFI);
    REQUIRE_EQ(network_settings_test_read_raw(), CLOCK_NETWORK_MODE_ETHERNET);
    REQUIRE_EQ(network_settings_test_network_mode_write_count(), 0);

    REQUIRE_EQ(clock_settings_save_network_mode(CLOCK_NETWORK_MODE_WIFI),
               ESP_OK);
    REQUIRE_EQ(clock_settings_load_network_mode(), CLOCK_NETWORK_MODE_WIFI);
}

}  // namespace

int main()
{
    test_board_has_no_ethernet_or_sd_card();
    test_only_wifi_is_selectable();
    test_cycle_stays_on_wifi();
    test_saved_ethernet_is_ignored_not_erased();
    std::puts("network mode DevKitC tests passed");
    return 0;
}
