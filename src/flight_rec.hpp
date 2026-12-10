#pragma once
// Flight recorder (wt::FlightLog in the "flog" flash partition): what the links, the voice
// delivery and the node's health looked like, once a second while voice is on the air and every
// 10 s otherwise, plus events. Read it back at home with the console command `flog`.
//
// Flash is only written while no voice is being sent or received (a sector erase stalls the
// chip for tens of ms); until then records wait in RAM. So the last seconds before a crash or
// power loss in the middle of an over are not in the log; everything up to the last pause is.
#include <cstdint>

#include "flight_log.hpp"

namespace flight_rec {

void init();                       // after board_io::init()
void boot(uint32_t session);       // writes the boot record
void event(wt::FlightEvent code, uint32_t a = 0, int32_t b = 0);  // any task (not an ISR)
void tick(uint32_t now);           // main loop
void flush_now();                  // before a wanted reboot

void dump();                       // console: the whole log as CSV lines
void clear();
void print_status();
uint32_t stored();                 // records in flash (counted at boot, then tracked)

}  // namespace flight_rec
