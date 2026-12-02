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

uint8_t nvs_u8(const char* key, uint8_t def);
void nvs_put_u8(const char* key, uint8_t value);
void nvs_get_blob(const char* key, void* out, size_t* len);
void nvs_save_blob(const char* key, const void* data, size_t len);

void set_node_name(const char* name);
void copy_node_name(char* out, size_t max_len);

uint16_t voltage_mv();
float temperature_c();

}  // namespace board_io
