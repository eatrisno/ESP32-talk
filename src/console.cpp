#include "console.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "airtime.hpp"
#include "voice_test.hpp"
#include "codec_bench.hpp"
#include "audio.hpp"
#include "board_io.hpp"
#include "distress.hpp"
#include "flight_rec.hpp"
#include "input.hpp"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "menu.hpp"
#include "mesh.hpp"
#include "net_ctrl.hpp"
#include "pairing.hpp"
#include "radio.hpp"
#include "range_test.hpp"
#include "range_walk.hpp"
#include "usb_headset.hpp"
#include "voice_gate.hpp"
#include "voicemail.hpp"

namespace console {
namespace {

struct StatusPeerRow {
    uint32_t id, age, relay_id;
    uint16_t voltage_mv;
    char name[12];
    int8_t rssi, uplink_rssi;
    bool relay, talking;
};

int snapshot_peers(StatusPeerRow* rows, int max_rows) {
    int nrows = 0;
    radio::peers_lock();
    uint32_t now = board_io::now_ms();
    for (const wt::Peer* p = radio::peers().begin(); p != radio::peers().end() && nrows < max_rows; ++p) {
        if (!p->used) continue;
        StatusPeerRow& r = rows[nrows++];
        r.id = p->id;
        r.age = wt::age_ms(now, p->last_ms) / 1000;
        memcpy(r.name, p->name, sizeof r.name);
        r.rssi = p->rssi;
        r.uplink_rssi = p->uplink_rssi;
        r.relay_id = p->relay_id;
        r.voltage_mv = p->voltage_mv;
        r.relay = p->hops != 0;
        r.talking = p->talking;
    }
    radio::peers_unlock();
    return nrows;
}

void print_signal_strength() {
    uint32_t now = board_io::now_ms();
    printf("\n=== [SIGNAL STRENGTH & LINK QUALITY] ===\n");
    int count = 0;
    radio::peers_lock();
    for (const wt::Peer* p = radio::peers().begin(); p != radio::peers().end(); ++p) {
        if (!p->used || wt::age_ms(now, p->last_ms) > wt::kPeerTimeoutMs) continue;  // skip never-heard paired peers
        count++;
        uint32_t age_s = wt::age_ms(now, p->last_ms) / 1000;
        int down_pct = wt::rssi_to_percent(p->rssi);
        int up_pct = wt::rssi_to_percent(p->uplink_rssi);
        char name[16] = "";
        if (p->name[0]) snprintf(name, sizeof(name), "%s", p->name);
        else snprintf(name, sizeof(name), "node-%04lx", (unsigned long)(p->id & 0xFFFF));

        char relay_str[32] = "Direct (P2P)";
        if (p->hops > 0) {
            snprintf(relay_str, sizeof(relay_str), "Mesh Relay (%u hops, via %04lx)",
                     p->hops, (unsigned long)(p->relay_id & 0xFFFF));
        }

        const char* quality = "EXCELLENT (100% Speech Clarity)";
        if (down_pct < 20) quality = "CRITICAL / MARGINAL (Near Sensitivity Floor)";
        else if (down_pct < 50) quality = "FAIR / WEAK (Edge of Range)";
        else if (down_pct < 80) quality = "GOOD (Through 2-3 Walls)";

        printf("  Peer #%d: [%-11s] ID: %08lx\n", count, name, (unsigned long)p->id);
        printf("    Signal Strength:  %3d%% (Downlink: %4d dBm)\n", down_pct, p->rssi);
        if (p->uplink_rssi != 0) {
            printf("    Uplink Return:    %3d%% (Uplink:   %4d dBm)\n", up_pct, p->uplink_rssi);
        }
        printf("    Link Margin:      +%.1f dB above -108 dBm sensitivity floor\n", p->rssi - (-108.0f));
        if (p->noise_floor != 0 && p->hops == 0) {
            // SNR is what decides decoding: a raised noise floor (headset/USB noise, busy channel)
            // costs range exactly like a weaker signal does.
            printf("    Noise / SNR:      floor %4d dBm, SNR %d dB\n", p->noise_floor, p->rssi - p->noise_floor);
        }
        printf("    Routing Path:     %s\n", relay_str);
        printf("    Link Quality:     %s\n", quality);
        printf("    Last Heard:       %lu sec ago%s\n", (unsigned long)age_s,
               p->talking ? " [TALKING NOW]" : "");
    }
    radio::peers_unlock();
    if (count == 0) {
        printf("  No peers currently detected on Channel %u.\n", radio::channel());
        printf("  Make sure peer nodes are powered on and on Channel %u.\n", radio::channel());
    }
    printf("=========================================\n\n");
}

void print_status() {
    radio::Stats r = radio::stats();
    audio::Stats a = audio::stats();
    char name[12];
    board_io::copy_node_name(name, sizeof name);
    printf("\n%s  node %08lx  ch %u [STATIC LOCK Ch 13, %s]  vol %u%% (pvol %u%%)  "
           "mic %s  mode %s%s%s%s\n",
           name, (unsigned long)radio::self_id(), radio::channel(), a.opus_tx ? "Opus 12k" : "ADPCM 32k",
           audio::volume(), audio::prompt_volume(), audio::talking() ? "OPEN" : "muted",
           net_ctrl::ptt_mode() ? "PTT" : "VOX Hands-Free",
           net_ctrl::repeater_mode() ? "  [REPEATER]" : "",
           net_ctrl::debug_audio() ? "  [DEBUG AUDIO]" : "  [QUIET AUDIO]",
           audio::loopback() ? "  [loopback]" : "");
    usb_headset::print_info();
    printf("  peers:\n");
    StatusPeerRow rows[wt::kMaxPeers];
    int nrows = snapshot_peers(rows, wt::kMaxPeers);
    int online = 0;
    for (int i = 0; i < nrows; i++) if (rows[i].age <= 15) online++;
    printf("  nearby now: %d online, %d paired/offline\n", online, nrows - online);
    for (int i = 0; i < nrows; i++) {
        if (rows[i].age > 15) {
            printf("    %-11s %08lx  OFFLINE (paired, %s)\n",
                   rows[i].name[0] ? rows[i].name : "?", (unsigned long)rows[i].id,
                   rows[i].age > wt::kPeerTimeoutMs / 1000 ? "not heard" : "last seen > 15 s ago");
            continue;
        }
        char relay_str[24] = "direct";
        if (rows[i].relay) {
            snprintf(relay_str, sizeof(relay_str), "relay (via %04lx)",
                     (unsigned long)(rows[i].relay_id & 0xFFFF));
        }
        char volt_str[18] = "";
        if (rows[i].voltage_mv > 0) {
            snprintf(volt_str, sizeof(volt_str), "  volt %.2fV", rows[i].voltage_mv / 1000.0f);
        }
        printf("    %-11s %08lx  %-16s  rssi %4d (%3d%%) [up %4d (%3d%%)]%s  seen %lus ago%s\n",
               rows[i].name[0] ? rows[i].name : "?", (unsigned long)rows[i].id,
               relay_str, rows[i].rssi, wt::rssi_to_percent(rows[i].rssi),
               rows[i].uplink_rssi, wt::rssi_to_percent(rows[i].uplink_rssi),
               volt_str, (unsigned long)rows[i].age,
               rows[i].talking ? "  talking" : "");
    }
    int8_t pwr = 0;
    esp_wifi_get_max_tx_power(&pwr);
    const char* lock_str = "auto";
    if (radio::payload_lock() == radio::PayloadLock::Fixed250B) lock_str = "fixed 250B";
    else if (radio::payload_lock() == radio::PayloadLock::Fixed1470B) lock_str = "fixed 1470B";
    printf("  radio: ESP-NOW v%lu  rate %s (Adaptive: %s)  bulk-max %u B (%s)  tx-power %d (%.2f dBm)\n",
           (unsigned long)radio::espnow_version(),
           radio::rate_mode_str(radio::rate_mode()),
           net_ctrl::adaptive_rate() ? "ON" : "OFF",
           static_cast<unsigned>(radio::max_bulk_plain_bytes() + wt::kHeaderLen + wt::kTagLen),
           lock_str, pwr, pwr * 0.25f);
    printf("  radio: tx %lu rx %lu relayed %lu retries %lu dup %lu rx-drop %lu auth-fail %lu tx-fail %lu log-drop %lu\n",
           (unsigned long)r.tx, (unsigned long)r.rx, (unsigned long)r.relayed,
           (unsigned long)r.tx_retries, (unsigned long)r.dup, (unsigned long)r.rx_drop,
           (unsigned long)r.auth_fail, (unsigned long)r.tx_fail, (unsigned long)r.log_drop);
    pairing::print_summary_line();
    uint16_t volt_mv = board_io::voltage_mv();
    char local_volt[24] = "N/A (GPIO5)";
    if (volt_mv > 0) snprintf(local_volt, sizeof(local_volt), "%.2f V", volt_mv / 1000.0f);
    uint32_t free_ram = esp_get_free_heap_size() / 1024;
    uint32_t min_ram = esp_get_minimum_free_heap_size() / 1024;
    printf("  system: Temp %.1f C | Volt %s | RAM Free %lu KB (min %lu KB)%s%s%s%s\n",
           board_io::temperature_c(), local_volt, (unsigned long)free_ram, (unsigned long)min_ram,
           menu::active() ? "  [MENU ACTIVE]" : "",
           distress::active() ? "  [DISTRESS ACTIVE]" : "",
           distress::peer_id() != 0 ? "  [REMOTE SOS HEARD]" : "",
           voicemail::outbox_pending() ? "  [VOICE NOTE IN OUTBOX]" : "");
    printf("  audio: sent %lu gated %lu played %lu lost %lu late %lu underrun %lu agc %.1fx\n",
           (unsigned long)a.frames_sent, (unsigned long)a.frames_gated, (unsigned long)a.frames_played,
           (unsigned long)a.lost, (unsigned long)a.late, (unsigned long)a.spk_underrun, a.agc_gain);
    printf("  codec: send %s, Opus decode %s, slowest encode %.1f ms of 40, overload fallbacks %lu\n",
           a.opus_tx ? "Opus 12k" : "ADPCM 32k", a.opus_rx ? "ready" : "UNAVAILABLE", a.enc_max_us / 1000.f,
           (unsigned long)a.enc_slow_trips);
    printf("  playout: delay %lu ms now (80 clean, up to 200 after a loss), waited for copies %lu times\n",
           (unsigned long)a.delay_ms, (unsigned long)a.holds);
    // Internal RAM is the scarce one (the line above includes the 8 MB of PSRAM).
    printf("  internal RAM: free %u B, lowest ever %u B, largest block %u B\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    const board_io::BootInfo& bi = board_io::boot_info();
    printf("  boot: #%lu after %s, up %lu s; crashes so far %lu",
           (unsigned long)bi.boots, board_io::reset_reason_str(bi.reason),
           (unsigned long)(board_io::now_ms() / 1000), (unsigned long)bi.crashes);
    if (bi.crashes) printf(" (last: %s)", board_io::reset_reason_str(bi.last_crash));
    printf("%s\n", bi.core_dump ? "; CORE DUMP IN FLASH (see README)" : "");
    if (bi.safe_mode) printf("  SAFE MODE: crash after crash, radio and voice only; power cycle to leave\n");
    flight_rec::print_status();
    auto hwm = [](const char* n) -> unsigned {
        TaskHandle_t h = xTaskGetHandle(n);
        return h ? static_cast<unsigned>(uxTaskGetStackHighWaterMark(h)) : 0u;
    };
    printf("  stack free (B): mic=%u spk=%u radio=%u usb_ev=%u usb_lib=%u console=%u\n\n",
           hwm("mic"), hwm("spk"), hwm("radio"), hwm("usb_ev"), hwm("usb_lib"),
           static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
}

void print_telemetry() {
    radio::Stats r = radio::stats();
    audio::Stats a = audio::stats();
    char name[12];
    board_io::copy_node_name(name, sizeof name);
    int8_t pwr = 0;
    esp_wifi_get_max_tx_power(&pwr);

    StatusPeerRow rows[wt::kMaxPeers];
    int nrows = snapshot_peers(rows, wt::kMaxPeers);

    printf("TELEM {\"node\":\"%s\",\"id\":\"%08lx\",\"ch\":%u,\"espnow_v\":%lu,\"rate\":\"%s\","
           "\"tx_dbm\":%.2f,\"volt_mv\":%u,\"temp_c\":%.1f,"
           "\"tx\":%lu,\"rx\":%lu,\"tx_fail\":%lu,\"tx_retries\":%lu,\"rx_drop\":%lu,\"relayed\":%lu,"
           "\"max_bulk_b\":%u,\"audio_sent\":%lu,\"audio_gated\":%lu,\"opus\":%d,\"enc_max_us\":%lu,"
           "\"audio_lost\":%lu,\"audio_underrun\":%lu,\"peers\":[",
           name, (unsigned long)radio::self_id(), radio::channel(),
           (unsigned long)radio::espnow_version(),
           radio::rate_mode_str(radio::rate_mode()), pwr * 0.25f,
           static_cast<unsigned>(board_io::voltage_mv()), board_io::temperature_c(),
           (unsigned long)r.tx, (unsigned long)r.rx, (unsigned long)r.tx_fail,
           (unsigned long)r.tx_retries, (unsigned long)r.rx_drop, (unsigned long)r.relayed,
           static_cast<unsigned>(radio::max_bulk_plain_bytes() + wt::kHeaderLen + wt::kTagLen),
           (unsigned long)a.frames_sent, (unsigned long)a.frames_gated,
           a.opus_tx ? 1 : 0, (unsigned long)a.enc_max_us,
           (unsigned long)a.lost, (unsigned long)a.spk_underrun);
    for (int i = 0; i < nrows; i++) {
        printf("%s{\"name\":\"%s\",\"id\":\"%08lx\",\"rssi\":%d,\"up_rssi\":%d,"
               "\"hops\":%u,\"volt_mv\":%u,\"age_s\":%lu}",
               i > 0 ? "," : "", rows[i].name[0] ? rows[i].name : "?",
               (unsigned long)rows[i].id, rows[i].rssi, rows[i].uplink_rssi,
               rows[i].relay ? 1u : 0u, static_cast<unsigned>(rows[i].voltage_mv),
               (unsigned long)rows[i].age);
    }
    printf("]}\n");
}

void selftest() {
    bool ok = true;
    auto check = [&](bool c, const char* what) {
        printf("  %s  %s\n", c ? "PASS" : "FAIL", what);
        ok &= c;
    };
    printf("selftest\n");
    wt::StreamFormat m = usb_headset::mic_format(), s = usb_headset::spk_format();
    check(usb_headset::mic_ready(), "headset microphone streaming");
    check(usb_headset::spk_ready(), "headset speaker streaming");
    uint32_t b0 = audio::stats().mic_bytes;
    vTaskDelay(pdMS_TO_TICKS(500));
    uint32_t got = audio::stats().mic_bytes - b0;
    uint32_t expect = m.valid() ? m.rate * m.frame_bytes() / 2 : 1;
    check(m.valid() && got > expect * 8 / 10 && got < expect * 12 / 10,
          "mic delivers samples at its nominal rate (+/-20%)");
    vTaskDelay(pdMS_TO_TICKS(1100));
    int16_t pk = audio::stats().mic_peak;
    char pl[80];
    snprintf(pl, sizeof pl, "mic is live, not digital silence (peak %d of 32767)", pk);
    check(pk > 8, pl);
    if (m.valid() && s.valid()) {
        float snr = wt::pipeline_selftest(m.rate, s.rate);
        char line[80];
        snprintf(line, sizeof line, "1 kHz tone through the voice path at %lu->%lu Hz: %.1f dB SNR",
                 (unsigned long)m.rate, (unsigned long)s.rate, snr);
        check(snr > 18.f, line);
    }
    check(radio::stats().tx_fail == 0 || radio::stats().tx > radio::stats().tx_fail * 20,
          "radio send failures under 5%");
    printf("%s. Then: 'loop' and speak, you should hear yourself about 0.2 s later.\n",
           ok ? "ALL PASS" : "FAILED");
}

void help() {
    printf(
        "\n  t          talk on/off\n"
        "  m / menu   open/close audio voice menu\n"
        "  mn mp ms mb  menu: next, previous, select, back (same as the buttons)\n"
        "  ptt        talk mode info\n"
        "  r / c      radar: check peer count and distance\n"
        "  pair       pair / add nodes into group (25s window, keeps existing peers)\n"
        "  pair fresh [N] reset old group and pair fresh for N nodes\n"
        "  pair info  display registered paired nodes\n"
        "  pair clear erase pairing group from NVS (open mesh)\n"
        "  vm         record voice mail / send\n"
        "  send       send recorded voice mail (or flush outbox)\n"
        "  sos        distress SOS on/off\n"
        "  range [N]  run range test with N probes (default 20)\n"
        "  walk       toggle walk range mode\n"
        "  repeater   toggle active repeater mode\n"
        "  debug      toggle quiet mode vs verbose debug alerts\n"
        "  + / -      volume\n"
        "  pvol [0..100] narrative voice prompt volume (saved to NVS)\n"
        "  p          ping all nodes\n"
        "  s          status, peers, counters\n"
        "  sig / rssi show peer signal strength\n"
        "  ch N       radio channel 1..13\n"
        "  backup N   set backup channel 0..13\n"
        "  rate [X]   PHY rate: 1m, 500k, 250k, auto\n"
        "  plock [X]  bulk payload lock: auto, 250, 1470\n"
        "  log [X]    packet logger: csv, json, off\n"
        "  airtime    estimated airtime/duty per PHY rate (live voice + v2 bulk)\n"
        "  vtest [S]  stream a test voice signal for S seconds (default 30; 'vtest stop')\n"
        "  lock       lock / unlock the buttons (same as Menu > Lock)\n"
        "  crash!     bench test: crash on purpose (3 in a row start safe mode)\n"
        "  simloss N  bench test: drop N%% of received packets (0 = off, not saved)\n"
        "  vstat [reset] voice frames received: delivery %%, filled by copies, longest gap\n"
        "  flog       print the flight recorder (CSV); 'flog stat', 'flog clear'\n"
        "  rstat      ask every node in range for its health counters\n"
        "  replay     play the last 30 s of received voice again\n"
        "  codecbench  time the voice codec on this chip (Opus encode/decode per 40 ms frame)\n"
        "  name X     set this node's name\n"
        "  loop       loopback test\n"
        "  selftest   check headset streams and audio path\n"
        "  reboot\n\n");
}

void handle_line(char* line) {
    if (!strcmp(line, "t")) {
        if (net_ctrl::ptt_mode()) net_ctrl::toggle_ptt();
        else net_ctrl::toggle_talk();
    } else if (!strcmp(line, "m") || !strcmp(line, "menu")) {
        if (menu::active()) menu::exit();
        else menu::enter();
    } else if (!strcmp(line, "mn")) {
        if (!menu::active()) menu::enter(); else menu::next();
    } else if (!strcmp(line, "mp")) {
        menu::prev();
    } else if (!strcmp(line, "ms")) {
        menu::select();
    } else if (!strcmp(line, "mb")) {
        menu::back();
    } else if (!strcmp(line, "ptt")) {
        printf("Talk Mode: Classic PTT (single mode)\n");
        audio::prompt_clear();
        audio::prompt(wt::PROMPT_PTT_ON);
    } else if (!strcmp(line, "replay")) {  // before "rep": that one matches by prefix
        printf(audio::replay_last() ? "replaying\n" : "nothing received yet\n");
    } else if (!strncmp(line, "repeater", 8) || !strncmp(line, "rep", 3)) {
        char* arg = line + (line[3] == 'e' ? 8 : 3);
        while (*arg == ' ') arg++;
        bool on = net_ctrl::repeater_mode();
        if (!strcmp(arg, "on") || !strcmp(arg, "1")) on = true;
        else if (!strcmp(arg, "off") || !strcmp(arg, "0")) on = false;
        else on = !on;
        net_ctrl::set_repeater_mode(on);
        printf("\nRepeater Mode: %s\n", on ? "ON (Active Range Extender)" : "OFF (Normal Node)");
    } else if (!strcmp(line, "debug")) {
        bool dbg = !net_ctrl::debug_audio();
        net_ctrl::set_debug_audio(dbg);
        printf("\nDebug Audio / Verbose Alerts: %s\n", dbg ? "ON (Verbose Alerts)" : "OFF (Quiet Mode)");
        audio::prompt_clear();
        audio::tone(dbg ? 800 : 400, 30, 200);
    } else if (!strcmp(line, "r") || !strcmp(line, "c")) {
        voicemail::radar_check();
    } else if (!strcmp(line, "vm") || !strcmp(line, "record")) {
        if (voicemail::recording()) voicemail::send();
        else voicemail::start_recording();
    } else if (!strcmp(line, "send")) {
        voicemail::send();
    } else if (!strcmp(line, "play") || !strcmp(line, "pvm")) {
        voicemail::play_inbox();
    } else if (!strcmp(line, "dismiss") || !strcmp(line, "dvm")) {
        voicemail::dismiss_inbox();
    } else if (!strcmp(line, "sos") || !strcmp(line, "distress")) {
        distress::toggle();
    } else if (!strncmp(line, "range", 5) || !strcmp(line, "test")) {
        int count = (strlen(line) > 6) ? atoi(line + 6) : 20;
        if (count <= 0 || count > 200) count = 20;
        range_walk::run_range_test(count);
    } else if (!strncmp(line, "pair", 4)) {
        char* arg = line + 4;
        while (*arg == ' ') arg++;
        if (!strcmp(arg, "clear") || !strcmp(arg, "reset")) {
            pairing::clear();
        } else if (!strcmp(arg, "status") || !strcmp(arg, "info")) {
            pairing::print_status();
        } else if (!strncmp(arg, "fresh", 5)) {
            char* farg = arg + 5;
            while (*farg == ' ') farg++;
            int grp_size = 0;
            if (isdigit(static_cast<unsigned char>(*farg))) {
                grp_size = atoi(farg);
                if (grp_size < 2) grp_size = 2;
                if (grp_size > 5) grp_size = 5;
            }
            pairing::start(static_cast<uint8_t>(grp_size), true);
        } else if (!strcmp(arg, "") || !strcmp(arg, "add") || !strcmp(arg, "join")) {
            pairing::start(0, false);
        } else if (isdigit(static_cast<unsigned char>(*arg))) {
            int grp_size = atoi(arg);
            if (grp_size < 2) grp_size = 2;
            if (grp_size > 5) grp_size = 5;
            pairing::start(static_cast<uint8_t>(grp_size), false);
        } else {
            printf("Usage: pair | pair add | pair <2..5> | pair fresh [N] | pair info | pair clear\n");
        }
    } else if (!strcmp(line, "walk")) {
        range_walk::toggle_walk_mode();
    } else if (!strcmp(line, "+")) {
        net_ctrl::volume_step(+10);
    } else if (!strcmp(line, "-")) {
        net_ctrl::volume_step(-10);
    } else if (!strncmp(line, "pvol", 4)) {
        char* arg = line + 4;
        while (*arg == ' ') arg++;
        if (isdigit(static_cast<unsigned char>(*arg))) {
            int pv = atoi(arg);
            if (pv < 0) pv = 0;
            if (pv > 100) pv = 100;
            audio::set_prompt_volume(static_cast<uint8_t>(pv));
            board_io::nvs_put_u8("pvol", static_cast<uint8_t>(pv));
            printf("Narrative prompt volume set to: %u%% (saved to NVS)\n", audio::prompt_volume());
            if (pv > 0) {
                audio::prompt_clear();
                audio::prompt(wt::PROMPT_READY);
            }
        } else {
            printf("Narrative prompt volume: %u%%\nUsage: pvol <0..100>\n", audio::prompt_volume());
        }
    } else if (!strcmp(line, "p")) {
        net_ctrl::send_ping();
    } else if (!strcmp(line, "s")) {
        print_status();
    } else if (!strcmp(line, "telem")) {
        print_telemetry();
    } else if (!strcmp(line, "sig") || !strcmp(line, "signal") || !strcmp(line, "rssi")) {
        print_signal_strength();
    } else if (!strcmp(line, "loop")) {
        audio::set_loopback(!audio::loopback());
        printf("loopback %s\n", audio::loopback() ? "ON (speak now)" : "off");
    } else if (!strcmp(line, "selftest")) {
        selftest();
    } else if (!strcmp(line, "lock")) {
        input::set_locked(!input::locked());
    } else if (!strcmp(line, "crash!")) {
        printf("crashing on purpose (bench test of the crash counter, core dump and safe mode)\n");
        fflush(stdout);
        abort();
    } else if (!strcmp(line, "reboot")) {
        flight_rec::flush_now();
        esp_restart();
    } else if (!strcmp(line, "flog")) {
        flight_rec::dump();
    } else if (!strcmp(line, "flog stat")) {
        flight_rec::print_status();
    } else if (!strcmp(line, "flog clear")) {
        flight_rec::clear();
    } else if (!strcmp(line, "rstat")) {
        net_ctrl::request_remote_stats();
    } else if (!strncmp(line, "ch ", 3)) {
        int target_ch = atoi(line + 3);
        if (target_ch >= 1 && target_ch <= 13) {
            net_ctrl::sync_channel_to_mesh(static_cast<uint8_t>(target_ch), net_ctrl::backup_channel());
        } else {
            printf("channel must be 1..13\n");
        }
    } else if (!strncmp(line, "backup ", 7)) {
        int bkp = atoi(line + 7);
        if (bkp >= 0 && bkp <= 13) {
            net_ctrl::set_backup_channel(static_cast<uint8_t>(bkp));
            printf("Backup channel set to: %u\n", net_ctrl::backup_channel());
        } else {
            printf("backup channel must be 0 (none) or 1..13\n");
        }
    } else if (!strncmp(line, "rate", 4)) {
        bool changed = true;
        if (!strcmp(line, "rate 1m") || !strcmp(line, "rate 1")) {
            net_ctrl::set_adaptive_rate(false);
            radio::set_rate_mode(radio::RATE_1M_L);
            board_io::nvs_put_u8("rate_m", static_cast<uint8_t>(radio::RATE_1M_L));
            printf("PHY Rate set to: %s (Adaptive OFF, saved to NVS)\n", radio::rate_mode_str(radio::RATE_1M_L));
        } else if (!strcmp(line, "rate 500k") || !strcmp(line, "rate 500")) {
            net_ctrl::set_adaptive_rate(false);
            radio::set_rate_mode(radio::RATE_LR_500K);
            board_io::nvs_put_u8("rate_m", static_cast<uint8_t>(radio::RATE_LR_500K));
            printf("PHY Rate set to: %s (Adaptive OFF, saved to NVS)\n", radio::rate_mode_str(radio::RATE_LR_500K));
        } else if (!strcmp(line, "rate 250k") || !strcmp(line, "rate 250")) {
            net_ctrl::set_adaptive_rate(false);
            radio::set_rate_mode(radio::RATE_LR_250K);
            board_io::nvs_put_u8("rate_m", static_cast<uint8_t>(radio::RATE_LR_250K));
            printf("PHY Rate set to: %s (Adaptive OFF, saved to NVS)\n", radio::rate_mode_str(radio::RATE_LR_250K));
        } else if (!strcmp(line, "rate auto")) {
            net_ctrl::set_adaptive_rate(true);
            printf("Adaptive PHY Rate: ENABLED (LR 250k <-> LR 500k <-> 1M_L with RSSI+retry+cooldown)\n");
        } else {
            changed = false;
            printf("Current PHY Rate: %s | Adaptive: %s\n",
                   radio::rate_mode_str(radio::rate_mode()),
                   net_ctrl::adaptive_rate() ? "ENABLED" : "MANUAL");
            printf("Usage: rate 1m | rate 500k | rate 250k | rate auto\n");
        }
        if (changed) {
            net_ctrl::config_changed();
            printf("(shared with the group)\n");
        }
    } else if (!strncmp(line, "plock", 5)) {
        char* arg = line + 5;
        while (*arg == ' ') arg++;
        if (!strcmp(arg, "auto")) {
            radio::set_payload_lock(radio::PayloadLock::Auto);
            board_io::nvs_put_u8("plock", static_cast<uint8_t>(radio::PayloadLock::Auto));
            printf("Payload lock: AUTO (<=1470 B on clean 500k/1M, <=250 B on LR 250k)\n");
        } else if (!strcmp(arg, "250") || !strcmp(arg, "250b")) {
            radio::set_payload_lock(radio::PayloadLock::Fixed250B);
            board_io::nvs_put_u8("plock", static_cast<uint8_t>(radio::PayloadLock::Fixed250B));
            printf("Payload lock: FIXED 250 B (ESP-NOW v1.0, saved to NVS)\n");
        } else if (!strcmp(arg, "1470") || !strcmp(arg, "1470b")) {
            radio::set_payload_lock(radio::PayloadLock::Fixed1470B);
            board_io::nvs_put_u8("plock", static_cast<uint8_t>(radio::PayloadLock::Fixed1470B));
            printf("Payload lock: FIXED 1470 B (ESP-NOW v2.0, saved to NVS)\n");
        } else {
            const char* cur = radio::payload_lock() == radio::PayloadLock::Fixed250B ? "250"
                            : (radio::payload_lock() == radio::PayloadLock::Fixed1470B ? "1470" : "auto");
            printf("Payload lock: %s (effective max bulk OTA %u B)\nUsage: plock auto | plock 250 | plock 1470\n",
                   cur, static_cast<unsigned>(radio::max_bulk_plain_bytes() + wt::kHeaderLen + wt::kTagLen));
        }
    } else if (!strncmp(line, "log", 3) && (line[3] == 0 || line[3] == ' ')) {
        char* arg = line + 3;
        while (*arg == ' ') arg++;
        if (!strcmp(arg, "csv")) {
            radio::set_log_mode(radio::LogMode::Csv);
            printf("PKT_CSV,timestamp_us,dir,msg_type,src_id,dst_id,seq_id,hop_count,rssi,send_status,rate_mode,payload_len,lat_us\n");
        } else if (!strcmp(arg, "json")) {
            radio::set_log_mode(radio::LogMode::Json);
            printf("Packet logger: JSON streaming ENABLED\n");
        } else if (!strcmp(arg, "off")) {
            radio::set_log_mode(radio::LogMode::Off);
            printf("Packet logger: OFF\n");
        } else {
            const char* m = radio::log_mode() == radio::LogMode::Csv ? "csv"
                          : (radio::log_mode() == radio::LogMode::Json ? "json" : "off");
            printf("Packet logger mode: %s\nUsage: log csv | log json | log off\n", m);
        }
    } else if (!strncmp(line, "vtest", 5) && (line[5] == 0 || line[5] == ' ')) {
        const char* arg = line[5] ? line + 6 : "";
        if (!strcmp(arg, "stop")) {
            voice_test::stop();
            printf("vtest stopping\n");
        } else {
            uint32_t secs = static_cast<uint32_t>(atoi(arg));
            if (voice_test::start(secs))
                printf("vtest: streaming test voice for %lu s on %s\n",
                       (unsigned long)(secs ? secs : 30), radio::rate_mode_str(radio::rate_mode()));
            else
                printf("vtest: could not start\n");
        }
    } else if (!strcmp(line, "codecbench")) {
        if (!codec_bench::start()) printf("codecbench: could not start task\n");
    } else if (!strncmp(line, "simloss", 7)) {
        radio::set_sim_loss(static_cast<uint8_t>(atoi(line + 7)));
        printf("simulated RX loss: %u%%\n", radio::sim_loss());
    } else if (!strncmp(line, "vstat", 5) && (line[5] == 0 || line[5] == ' ')) {
        if (!strcmp(line, "vstat reset")) {
            voice_test::reset_stats();
            printf("vstat cleared\n");
        } else {
            voice_test::print_stats();
        }
    } else if (!strcmp(line, "airtime")) {
        // Live voice, one 40 ms frame: Opus = 1 packet (frame + copy, 124 B); ADPCM fallback =
        // 2 packets (frame, copy) of 167 B each.
        constexpr size_t kOpusPlain = wt::kVoiceHdr + 2 * wt::kOpusBytes;
        constexpr size_t kAdpcmPlain = wt::kVoiceHdr + wt::kAdpcmCodedBytes;
        constexpr size_t kVmBatchPlain = sizeof(wt::VoicemailBatchHeader) +
                                         wt::kMaxVmBatchFrames * sizeof(wt::VoicemailBatchItem);  // 1334 B (320 ms bulk)
        struct Row { const char* name; uint32_t kbps; };
        const Row rows[] = {{"LR 250k", 250}, {"LR 500k", 500}, {"1M", 1000}};
        printf("%-8s %-12s %7s %7s %11s\n", "PHY", "profile", "us/pkt", "duty", "with relay");
        for (const Row& r : rows) {
            printf("%-8s %-12s %7lu %6.1f%% %10.1f%%\n", r.name, "Opus 1 pkt",
                   (unsigned long)wt::airtime_us(kOpusPlain, r.kbps),
                   100.f * wt::airtime_duty(kOpusPlain, r.kbps),
                   100.f * wt::airtime_duty(kOpusPlain, r.kbps, 1.f));
            printf("%-8s %-12s %7lu %6.1f%% %10.1f%%\n", r.name, "ADPCM 2 pkt",
                   (unsigned long)wt::airtime_us(kAdpcmPlain, r.kbps),
                   100.f * wt::airtime_duty(kAdpcmPlain, r.kbps, 1.f),
                   100.f * wt::airtime_duty(kAdpcmPlain, r.kbps, 3.f));
            printf("%-8s %-12s %7lu %6s %10s\n", r.name, "VM-v2(8f)",
                   (unsigned long)wt::airtime_us(kVmBatchPlain, r.kbps), "-", "-");
        }
        printf("Estimates only (192 us preamble, 43 B 802.11 overhead assumed).\n");
    } else if (!strncmp(line, "name ", 5) && line[5]) {
        board_io::set_node_name(line + 5);
        net_ctrl::broadcast_state();
        printf("name %.11s\n", line + 5);
    } else if (line[0]) {
        help();
    }
}

void drain_packet_logs() {
    if (radio::log_mode() == radio::LogMode::Off) return;
    radio::LogEvent ev;
    int budget = 32;
    while (budget-- > 0 && radio::pop_log_event(ev)) {
        const char* dir = (ev.direction == 0) ? "tx" : (ev.direction == 1 ? "rx" : "relay");
        if (radio::log_mode() == radio::LogMode::Csv) {
            printf("PKT_CSV,%llu,%s,%u,%08lx,%08lx,%lu,%u,%d,%u,%u,%u,%u\n",
                   (unsigned long long)ev.timestamp_us, dir, ev.msg_type,
                   (unsigned long)ev.src_id, (unsigned long)ev.dst_id,
                   (unsigned long)ev.seq_id, ev.hop_count, ev.rssi,
                   ev.send_status, ev.rate_mode, ev.payload_len, ev.lat_us);
        } else if (radio::log_mode() == radio::LogMode::Json) {
            printf("PKT_JSON {\"ts_us\":%llu,\"dir\":\"%s\",\"type\":%u,\"src\":\"%08lx\","
                   "\"dst\":\"%08lx\",\"seq\":%lu,\"hops\":%u,\"rssi\":%d,\"status\":%u,"
                   "\"rate\":%u,\"len\":%u,\"lat_us\":%u}\n",
                   (unsigned long long)ev.timestamp_us, dir, ev.msg_type,
                   (unsigned long)ev.src_id, (unsigned long)ev.dst_id,
                   (unsigned long)ev.seq_id, ev.hop_count, ev.rssi,
                   ev.send_status, ev.rate_mode, ev.payload_len, ev.lat_us);
        }
    }
}

void console_task(void*) {
    char line[64];
    size_t n = 0;
    for (;;) {
        drain_packet_logs();
        int c = getchar();
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (c == '\r') continue;
        if (c != '\n') {
            if (n < sizeof line - 1) line[n++] = static_cast<char>(c);
            continue;
        }
        line[n] = 0;
        n = 0;
        handle_line(line);
    }
}

}  // namespace

void start() {
    xTaskCreatePinnedToCore(console_task, "console", 8192, nullptr, 3, nullptr, 0);
}

}  // namespace console
