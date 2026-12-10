#pragma once
// Board I/O, NVS persistence, node identity, voltage/temp sensors, and status LED.
#include <cstddef>
#include <cstdint>

namespace board_io {

void init();
void tick(uint32_t now);
void update_led(uint32_t now);

uint32_t now_ms();
uint32_t next_session();

// Why this boot happened, and how often the node has reset by itself (kept in NVS), so a reset
// in the field is noticed afterwards. Shown by the console command `s`.
struct BootInfo {
    uint32_t boots = 0;         // all boots since the flash was erased
    uint32_t crashes = 0;       // of those: panic, watchdog or brownout
    uint8_t  reason = 0;        // esp_reset_reason() of this boot
    uint8_t  last_crash = 0;    // reason of the most recent crash, 0 = none yet
    bool     crashed = false;   // this boot followed a crash
    bool     core_dump = false; // a core dump of the last panic is in flash
    uint8_t  crash_run = 0;     // crashes in a row up to this boot
    bool     safe_mode = false; // too many in a row: radio and voice only (see boot_guard.hpp)
};
const BootInfo& boot_info();
const char* reset_reason_str(uint8_t reason);

uint8_t nvs_u8(const char* key, uint8_t def);
void nvs_put_u8(const char* key, uint8_t value);
void nvs_get_blob(const char* key, void* out, size_t* len);
void nvs_save_blob(const char* key, const void* data, size_t len);

void set_node_name(const char* name);
void copy_node_name(char* out, size_t max_len);

uint16_t voltage_mv();
float temperature_c();

}  // namespace board_io
