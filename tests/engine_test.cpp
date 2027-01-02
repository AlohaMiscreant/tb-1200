/* PotentialKits engine test (x86, ASan): the real mpc_engine() driven the way the wrapper drives it, against a scratch
 * sample library: scan -> Generate -> decode -> pad notes sound -> state round trip -> reroll/lock/clear ->
 * Match Levels -> Export (Lucky Dip's own checks), then PotentialKits': pad tiles, PITCH / DECAY / CHOKE in playback and
 * in the exported kit, KIT STYLES, ROLL at each wildness, USER kits, and the change reports to the host.
 * Build: see BUILD.md (g++ -fsanitize=address,undefined ... tests/engine_test.cpp src/engine.cpp). */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string>
#include <thread>
#include <chrono>
extern "C" {
#include "engine.h"
}
#include "ld_core.h"
#include "ld_xpm.h"
static int fails;
#define CHECK(c, ...) do { bool ok_ = (c); printf("%s ", ok_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)   /* c once: it may play audio */
static void put_le(std::string &s, uint32_t v, int n) { for (int i = 0; i < n; i++) s += (char)((v >> (8 * i)) & 255); }
static std::string wav(int amp, int frames) {
    std::string d;
    for (int i = 0; i < frames; i++) put_le(d, (uint16_t)(int16_t)((i % 40) < 20 ? amp : -amp), 2);
    std::string f = "RIFF"; put_le(f, 36 + d.size(), 4); f += "WAVEfmt "; put_le(f, 16, 4); put_le(f, 1, 2); put_le(f, 1, 2);
    put_le(f, 44100, 4); put_le(f, 88200, 4); put_le(f, 2, 2); put_le(f, 16, 2); f += "data"; put_le(f, d.size(), 4); return f + d;
}
static const mpc_engine_t *E;
static std::string get(void *h, const char *k) { char b[8192] = ""; E->get_param(h, k, b, sizeof b); return b; }
static void trig(void *h, const char *k) { E->set_param(h, k, "1.000000"); }
static bool wait_for(void *h, const char *key, const char *prefix, int ms = 5000) {
    for (int t = 0; t < ms; t += 20) { if (get(h, key).compare(0, strlen(prefix), prefix) == 0) return true; std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
    return false;
}
static int peak(void *h, int blocks) {
    int pk = 0; int16_t out[256];
    for (int b = 0; b < blocks; b++) { E->render(h, out, 128); for (int i = 0; i < 256; i++) pk = std::max(pk, abs((int)out[i])); }
    return pk;
}

int main() {
    E = mpc_engine();
    char tmpl[] = "/tmp/pkengXXXXXX";
    std::string root = mkdtemp(tmpl), lib = root + "/lib", plug = root + "/VST2 Plugins/AlohaMiscreant - VST - TB-1200", data = plug + "/data";
    const char *dirs[] = {"Kicks", "Snares", "Claps", "Fx", "Synth"};
    for (size_t d = 0; d < 5; d++)
        for (int k = 1; k <= 3; k++) {
            ld::make_dirs(lib + "/" + dirs[d]);
            ld::write_text(lib + "/" + dirs[d] + "/s" + std::to_string(k) + ".wav", wav(d == 0 ? 20000 : 5000, 8000));
        }
    ld::make_dirs(data);
    ld::write_text(data + "/tb1200.conf", "root=" + lib + "\nexport_dir=" + root + "/kits\n");

    void *bare = E->create((root + "/bare").c_str());
    CHECK(wait_for(bare, "status", "STANDBY"), "no folder is scanned until one is chosen: \"%s\"", get(bare, "status").c_str());
    CHECK(get(bare, "lib_info") == "STANDBY" && get(bare, "src_loc_name") == "NOT SET" && get(bare, "src2_loc_name") == "NOT SET"
          && get(bare, "exp_loc_name") == "NOT SET" && get(bare, "src_sub_name") == "NOT SET" && get(bare, "src2_sub_name") == "NOT SET",
          "every library box says NOT SET until one is chosen (%s / %s)", get(bare, "src_sub_name").c_str(), get(bare, "src2_sub_name").c_str());
    E->destroy(bare);

    void *h = E->create(plug.c_str());
    CHECK(h, "create");
    CHECK(wait_for(h, "status", "15 SAMPLES"), "scan finished: \"%s\"", get(h, "status").c_str());
    /* a second copy with no folder of its own must not replace the library the first one already built */
    void *extra = E->create((root + "/second").c_str());
    CHECK(wait_for(extra, "status", "STANDBY"), "second instance has no folder yet: \"%s\"", get(extra, "status").c_str());
    CHECK(get(h, "lib_info") == "15 SAMPLES", "second instance does not clear the library (%s)", get(h, "lib_info").c_str());
    E->destroy(extra);
    CHECK(get(h, "pad1_name") == "(empty)", "pads start empty");
    /* a brand-new track (no saved state): the selected pad's default categories are lit from the start, locks are not */
    CHECK(get(h, "sel_pad") == "1" && get(h, "sel_cat_kick_on") == "1" && get(h, "sel_cat_snare_on") == "0" && get(h, "sel_lock_on") == "0",
          "fresh instance: pad 1 shows its default pool (kick) lit (kick=%s snare=%s)", get(h, "sel_cat_kick_on").c_str(), get(h, "sel_cat_snare_on").c_str());
    CHECK(peak(h, 4) == 0, "silent with no kit");

    trig(h, "generate");
    CHECK(get(h, "status") == "KIT LOADED", "generate: \"%s\"", get(h, "status").c_str());
    CHECK(get(h, "banner") == "KIT LOADED", "the status window flashes KIT LOADED (%s)", get(h, "banner").c_str());
    CHECK(get(h, "pad1_name") != "(empty)" && get(h, "pad1_pill") == "KICK", "pad 1 = %s (%s)", get(h, "pad1_name").c_str(), get(h, "pad1_pill").c_str());
    int filled = 0; for (int i = 1; i <= 16; i++) filled += get(h, ("pad" + std::to_string(i) + "_name").c_str()) != "(empty)";
    CHECK(filled > 0, "%d pads assigned", filled);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));       /* decode */
    uint8_t on[3] = {0x90, 0, 127};
    E->midi(h, on, 3);
    int pk = peak(h, 8);
    CHECK(pk > 10000, "note 0 (drum-pad layout) plays pad 1, peak %d", pk);
    peak(h, 100);      /* let the 8000-frame one-shot finish */
    CHECK(peak(h, 4) == 0, "one-shot ends");
    on[1] = 36; E->midi(h, on, 3);
    CHECK(peak(h, 8) > 10000, "note 36 plays pad 1 too");
    peak(h, 100);
    on[1] = 20; E->midi(h, on, 3);
    CHECK(peak(h, 8) == 0, "note 20 is not a pad");

    std::string st = get(h, "state");
    void *h2 = E->create(plug.c_str());
    E->set_param(h2, "state", st.c_str());
    CHECK(get(h2, "pad1_name") == get(h, "pad1_name"), "state restores the kit on a second instance");
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    { uint8_t m0[3] = {0x90, 0, 127}; E->midi(h2, m0, 3); }
    CHECK(peak(h2, 8) > 10000, "restored kit plays");

    std::string before = get(h, "pad1_name");
    E->set_param(h, "pad1_lock", "1");
    trig(h, "generate");
    CHECK(get(h, "pad1_name") == before && get(h, "pad1_pill") == "KICK" && get(h, "pad1_lock_on") == "1", "locked pad survives Generate and is lit (%s)", get(h, "pad1_pill").c_str());
    trig(h, "pad1_reroll");
    CHECK(get(h, "status").find("locked") != std::string::npos, "reroll on a locked pad refuses: \"%s\"", get(h, "status").c_str());
    E->set_param(h, "pad1_lock", "0");
    E->set_param(h, "sel_pad", "2");
    CHECK(get(h, "sel_pad") == "2" && get(h, "sel_name") == get(h, "pad2_name"), "sel_* follows the selected pad");
    CHECK(get(h, "sel_cat_snare_on") == "1" && get(h, "sel_cat_instrument_on") == "0", "pad 2 shows its default pool (snare) lit");
    E->set_param(h, "sel_cat_instrument", "1");
    E->set_param(h, "sel_cat_snare", "0");
    CHECK(get(h, "pad2_pill") == "INSTRUMENT" && get(h, "sel_cat_instrument_on") == "1", "per-pad pool override: %s", get(h, "pad2_pill").c_str());
    E->set_param(h, "sel_cat_bass", "1");
    CHECK(get(h, "pad2_pill") == "BASS+", "two categories: %s", get(h, "pad2_pill").c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(450));   /* a flip back within 400 ms is the same touch */
    E->set_param(h, "sel_cat_bass", "0");
    trig(h, "sel_reroll");
    CHECK(get(h, "sel_cat") == "instrument", "pad 2 rerolled from the instrument pool (%s)", get(h, "sel_cat").c_str());
    trig(h, "sel_clear");
    CHECK(get(h, "pad2_name") == "(empty)", "clear");

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    trig(h, "normalise");
    CHECK(get(h, "status") == "Levels matched", "match levels");
    int g1 = atoi(get(h, "pad1_gain").c_str());
    CHECK(g1 < 100 && g1 >= 15, "loud kick turned down toward the quiet pads: %d%%", g1);

    trig(h, "export");
    CHECK(wait_for(h, "status", "KIT EXPORTED"), "export: \"%s\"", get(h, "status").c_str());
    CHECK(get(h, "banner") == "KIT EXPORTED", "the status window flashes KIT EXPORTED (%s)", get(h, "banner").c_str());
    CHECK(get(h, "export_name").compare(0, 7, "TB 1200") == 0, "export name %s", get(h, "export_name").c_str());
    std::vector<uint8_t> xb;
    CHECK(ld::read_file(root + "/kits/" + get(h, "export_name") + "/" + get(h, "export_name") + ".xpm", xb), "xpm written");
    { std::vector<uint8_t> gone; CHECK(!ld::read_file(root + "/kits/" + get(h, "export_name") + "/MANIFEST.txt", gone), "export does not write MANIFEST.txt"); }

    /* settings: the folder in tb1200.conf is shown and scanned; a project can point at a narrower one */
    CHECK(get(h, "src_loc_name").find("lib") != std::string::npos && get(h, "lib_info") == "15 SAMPLES", "conf folder is shown: %s / %s", get(h, "src_loc_name").c_str(), get(h, "lib_info").c_str());
    std::string st2 = get(h, "state");
    CHECK(st2.find("\nsrc=" + lib + "\n") != std::string::npos, "state records the conf folder");
    void *h3 = E->create(plug.c_str());
    E->set_param(h3, "state", ("LD1\nsrc=" + lib + "/Kicks\nexp=" + root + "/chosen\n").c_str());
    CHECK(wait_for(h3, "status", "3 SAMPLES"), "saved source triggers a scan of just that folder: \"%s\"", get(h3, "status").c_str());
    CHECK(get(h3, "lib_info") == "3 SAMPLES", "lib_info %s", get(h3, "lib_info").c_str());
    CHECK(get(h3, "src_loc_name").find("Kicks") != std::string::npos && get(h3, "exp_loc_name").find("chosen") != std::string::npos, "labels: %s | %s", get(h3, "src_loc_name").c_str(), get(h3, "exp_loc_name").c_str());
    trig(h3, "generate");
    int k3 = 0; for (int i = 1; i <= 16; i++) k3 += get(h3, ("pad" + std::to_string(i) + "_name").c_str()) != "(empty)";
    int kicks = 0; for (int i = 1; i <= 16; i++) kicks += get(h3, ("pad" + std::to_string(i) + "_pill").c_str()) == "KICK";
    CHECK(k3 == 16 && kicks == 16 && get(h3, "pad1_pill") == "KICK" && get(h3, "pad2_name") != "(empty)",
          "a kicks-only folder still fills every pad from the kicks: %d pads, pad2 %s/%s", k3, get(h3, "pad2_pill").c_str(), get(h3, "pad2_name").c_str());
    trig(h3, "export");
    CHECK(wait_for(h3, "status", "KIT EXPORTED"), "export: \"%s\"", get(h3, "status").c_str());
    std::vector<uint8_t> xb3;
    CHECK(ld::read_file(root + "/chosen/" + get(h3, "export_name") + "/" + get(h3, "export_name") + ".xpm", xb3), "xpm landed in the chosen export folder");
    trig(h3, "src_loc_next");
    CHECK(get(h3, "status").compare(0, 6, "Source") == 0, "stepping the source says to rescan: \"%s\"", get(h3, "status").c_str());
    /* the second box is another library, not a folder inside the first */
    {
        std::string lib2 = root + "/lib2";
        ld::make_dirs(lib2 + "/Snares");
        ld::write_text(lib2 + "/Snares/s1.wav", wav(5000, 8000));
        CHECK(get(h, "src_sub_name") == "NOT SET", "the second drum library starts unset (%s)", get(h, "src_sub_name").c_str());
        void *h4 = E->create(plug.c_str());
        E->set_param(h4, "state", ("LD1\nsrc=" + lib + "\nsrcb=" + lib2 + "\n").c_str());
        CHECK(wait_for(h4, "status", "16 SAMPLES"), "both drum libraries are scanned: \"%s\"", get(h4, "status").c_str());
        CHECK(get(h4, "src_sub_name").find("lib2") != std::string::npos, "second box names the second library (%s)", get(h4, "src_sub_name").c_str());
        std::string back = get(h4, "state");
        CHECK(back.find("\nsrcb=" + lib2 + "\n") != std::string::npos, "the second library is saved");
        E->destroy(h4);
    }
    /* follow stays on: playing a pad always selects it */
    {
        CHECK(get(h3, "follow") == "1", "follow is on");
        uint8_t n3[3] = {0x90, 3, 100};
        E->midi(h3, n3, 3);
        CHECK(get(h3, "sel_pad") == "4", "note 3 selects pad 4");
        trig(h3, "pad7_play");
        CHECK(get(h3, "sel_pad") == "7", "a PLAY button selects its pad too");
        E->set_param(h3, "follow", "0");
        n3[1] = 9; E->midi(h3, n3, 3);
        CHECK(get(h3, "sel_pad") == "10" && get(h3, "follow") == "1", "follow stays on (%s)", get(h3, "sel_pad").c_str());
        CHECK(get(h3, "state").find("\nfollow=1\n") != std::string::npos, "follow is saved on");
    }
    /* the category toggles show the SELECTED pad's pool and follow the selection; Unlock All clears the lit locks */
    {
        E->set_param(h3, "pad2_lock", "1");
        E->set_param(h3, "sel_pad", "2");
        E->set_param(h3, "sel_cat_instrument", "1");
        CHECK(get(h3, "sel_cat_instrument_on") == "1" && get(h3, "sel_cat_snare_on") == "1" && get(h3, "sel_cat_kick_on") == "0", "pad 2 selected: default snare plus the added melodic lit");
        uint8_t n0[3] = {0x90, 0, 100};
        E->midi(h3, n0, 3);
        CHECK(get(h3, "sel_pad") == "1" && get(h3, "sel_cat_instrument_on") == "0" && get(h3, "sel_cat_kick_on") == "1", "following to pad 1: its own default (kick) is lit, melodic is not");
        n0[1] = 1; E->midi(h3, n0, 3);
        CHECK(get(h3, "sel_cat_instrument_on") == "1" && get(h3, "pad2_lock_on") == "1" && get(h3, "sel_lock_on") == "1", "back on pad 2: melodic and lock lit");
        trig(h3, "unlock_all");
        CHECK(get(h3, "pad2_lock_on") == "0" && get(h3, "sel_lock_on") == "0", "Unlock All clears the lit locks");
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        E->set_param(h3, "sel_cat_instrument", "0");
    }
    /* samples are always copied into the kit, even if an old project asks to link */
    E->set_param(h3, "export_mode", "1");
    trig(h3, "export");
    CHECK(wait_for(h3, "status", "KIT EXPORTED"), "copy export: \"%s\"", get(h3, "status").c_str());
    {
        std::string kd = root + "/chosen/" + get(h3, "export_name");
        std::string cmd2 = "find '" + kd + "' -type l | grep -c . > " + root + "/links.txt";
        if (system(cmd2.c_str()) < 0) {}
        std::vector<uint8_t> lk; ld::read_file(root + "/links.txt", lk);
        CHECK(lk.empty() || lk[0] == '0', "samples are copies, not links (%c)", lk.empty() ? '0' : lk[0]);
    }
    E->set_param(h3, "skip_loops", "0");
    E->set_param(h3, "max_size", "3");
    E->set_param(h3, "prevent_dup", "0");
    E->set_param(h3, "sp_colour", "0");
    std::string st3 = get(h3, "state");
    CHECK(st3.find("\nloops=1\n") != std::string::npos && st3.find("\nsize=2\n") != std::string::npos && st3.find("\nlink=0\n") != std::string::npos && st3.find("\ndup=1\n") != std::string::npos && st3.find("\nsp=1\n") != std::string::npos, "loops, size, duplicates and 12-bit stay on; samples are copied");
    CHECK(get(h3, "max_size") == "2" && get(h3, "skip_loops") == "1" && get(h3, "prevent_dup") == "1" && get(h3, "sp_colour") == "1" && get(h3, "follow") == "1", "locked settings read back at 2 MB");
    E->destroy(h3);

    /* the kicks-only project saved its own folder; put the full library back for the rest of the test */
    ld::write_text(data + "/tb1200.conf", "root=" + lib + "\nexport_dir=" + root + "/kits\n");

    /* ---- PotentialKits ---- */
    {
        void *k = E->create(plug.c_str());
        CHECK(wait_for(k, "status", "15 SAMPLES"), "PK: library");
        char key[64];
        while (mpc_engine_changed(k, key, sizeof key)) {}
        /* KIT STYLES: pools, pitch, decay and choke on every unlocked pad, then a dip */
        trig(k, "style_2");   /* a disc rolls from the current pad map, it does not load BOOM BAP */
        CHECK(get(k, "status") == "KIT LOADED", "disc: \"%s\"", get(k, "status").c_str());
        E->set_param(k, "sel_pad", "9");
        CHECK(get(k, "sel_pitch") == "0" && get(k, "pad9_name").size() > 1, "disc keeps the mapped pitch and fills the pad (%s)", get(k, "pad9_name").c_str());
        E->set_param(k, "sel_pad", "6");
        CHECK(get(k, "sel_choke") == "0" && get(k, "sel_decay") == "100", "disc does not apply a style choke or decay (%s, %s)", get(k, "sel_choke").c_str(), get(k, "sel_decay").c_str());
        bool saw_gain = false, saw_pitch = false;
        while (mpc_engine_changed(k, key, sizeof key)) { saw_gain |= !strcmp(key, "pad1_gain"); saw_pitch |= !strcmp(key, "sel_pitch"); }
        CHECK(saw_gain && saw_pitch, "a style tells the host what changed");
        /* keycaps show no sample name; a tap still selects and plays */
        CHECK(get(k, "tile_1").empty() && get(k, "pad1_name").size() > 1, "no name on the key (%s / %s)", get(k, "tile_1").c_str(), get(k, "pad1_name").c_str());
        E->set_param(k, "pad1_lock", "1");
        CHECK(get(k, "tile_1").empty() && get(k, "pad1_lock_on") == "1", "a locked pad still has a blank key");
        E->set_param(k, "pad1_lock", "0");
        E->set_param(k, "tile_3", "1");
        CHECK(get(k, "sel_pad") == "6", "a tile tap during the first 3 s is ignored");
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        peak(k, 200);
        E->set_param(k, "tile_3", "1");
        CHECK(get(k, "sel_pad") == "3" && get(k, "tile_3_on") == "1" && get(k, "tile_6_on") == "0", "a tile tap selects its pad");
        CHECK(peak(k, 8) > 1000, "and plays it");
        peak(k, 200);
        /* PITCH: an octave up plays the 8000-frame sample in half the time; DECAY shortens it; both survive a state round trip */
        E->set_param(k, "sel_pad", "1");
        E->set_param(k, "sel_decay", "100");
        auto length = [&](void *hh) { uint8_t m[3] = {0x90, 0, 127}; E->midi(hh, m, 3); int b = 0; int16_t o[256];
            for (; b < 200; b++) { E->render(hh, o, 128); int pk2 = 0; for (int i = 0; i < 256; i++) pk2 = std::max(pk2, abs((int)o[i])); if (b > 0 && pk2 < 50) break; } return b; };
        E->set_param(k, "sel_pitch", "0");
        int full = length(k);
        E->set_param(k, "sel_pitch", "12");
        int up = length(k);
        CHECK(full >= 60 && up <= full / 2 + 2 && up >= full / 2 - 2, "TUNE +12 plays twice as fast: %d blocks vs %d", up, full);
        E->set_param(k, "sel_pitch", "0");
        E->set_param(k, "kit_pitch", "12");
        int gup = length(k);
        CHECK(get(k, "kit_pitch") == "12" && gup <= full / 2 + 2 && gup >= full / 2 - 2, "kit PITCH +12 plays twice as fast: %d blocks vs %d", gup, full);
        E->set_param(k, "kit_pitch", "0");
        E->set_param(k, "sel_decay", "20");
        int dec = length(k);
        CHECK(dec < full / 3, "DECAY 20 ends the sample sooner: %d blocks vs %d", dec, full);
        /* CHOKE: a pad cuts off another in its group */
        E->set_param(k, "sel_decay", "100");
        E->set_param(k, "sel_choke", "2");
        E->set_param(k, "sel_pad", "2"); E->set_param(k, "sel_choke", "2"); E->set_param(k, "sel_decay", "100"); E->set_param(k, "sel_pitch", "0");
        E->set_param(k, "sel_gain", "0");   /* pad 2 silent, so what we hear is pad 1 */
        { uint8_t m[3] = {0x90, 0, 127}; E->midi(k, m, 3); }
        peak(k, 4);
        { uint8_t m[3] = {0x90, 1, 127}; E->midi(k, m, 3); }
        peak(k, 4);
        CHECK(peak(k, 4) < 50, "choke group 2: pad 2 cut pad 1 off");
        E->set_param(k, "sel_gain", "100");
        std::string ks = get(k, "state");
        CHECK(ks.find("px\t0\t0\t100\t2\t0\n") != std::string::npos && ks.find("px\t1\t0\t100\t2\t0\n") != std::string::npos, "pitch/decay/choke are saved");
        void *k2 = E->create(plug.c_str());
        E->set_param(k2, "state", ks.c_str());
        E->set_param(k2, "sel_pad", "9");
        CHECK(get(k2, "sel_pitch") == "0", "and restored (%s)", get(k2, "sel_pitch").c_str());
        E->destroy(k2);
        /* export: a changed pad is written as heard (a new WAV), choke becomes the mute group, plain pads are copied */
        E->set_param(k, "export_mode", "0");
        E->set_param(k, "sel_pad", "1"); E->set_param(k, "sel_pitch", "12");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        trig(k, "export");
        CHECK(wait_for(k, "status", "KIT EXPORTED"), "PK export: \"%s\"", get(k, "status").c_str());
        {
            std::string nm = get(k, "export_name"), x = root + "/kits/" + nm + "/" + nm + ".xpm";
            std::vector<uint8_t> xb2; ld::read_file(x, xb2);
            std::string xs(xb2.begin(), xb2.end());
            CHECK(xs.find("<MuteGroup>2</MuteGroup>") != std::string::npos, "choke 2 -> MuteGroup 2 in the program");
            std::vector<uint8_t> mf;
            CHECK(!ld::read_file(root + "/kits/" + nm + "/MANIFEST.txt", mf), "a pitched export still writes no MANIFEST.txt");
            ld::Pcm pc; CHECK(ld::decode(root + "/kits/" + nm + "/KICK 1.wav", pc) && pc.frames() >= 3900 && pc.frames() <= 4100, "the as-heard WAV is an octave up: %u frames", (unsigned)pc.frames());
        }
        /* a pitched pad is written as heard even if link mode is requested */
        E->set_param(k, "export_mode", "1");
        trig(k, "export");
        CHECK(wait_for(k, "status", "KIT EXPORTED"), "copy stays on");
        {
            std::string nm = get(k, "export_name");
            std::vector<uint8_t> xb2; ld::read_file(root + "/kits/" + nm + "/" + nm + ".xpm", xb2);
            std::string xs(xb2.begin(), xb2.end());
            CHECK(xs.find("<TuneCoarse>12</TuneCoarse>") == std::string::npos, "copied kit bakes the pitch into the wav");
            CHECK(xs.find("<SampleName>KICK 1</SampleName>") != std::string::npos, "copied kit uses the type name");
        }
        E->set_param(k, "sel_pitch", "0");
        /* ROLL at each wildness: MILD keeps most pads, MEDIUM and WILD make a new kit */
        std::string b1[16];
        for (int i = 0; i < 16; i++) b1[i] = get(k, ("pad" + std::to_string(i + 1) + "_name").c_str());
        E->set_param(k, "wild", "0"); trig(k, "dice");
        int same = 0; for (int i = 0; i < 16; i++) same += get(k, ("pad" + std::to_string(i + 1) + "_name").c_str()) == b1[i];
        CHECK(same >= 10, "MILD rolls only a few pads: %d of 16 kept (%s)", same, get(k, "status").c_str());
        E->set_param(k, "wild", "2"); trig(k, "dice");
        CHECK(get(k, "status") == "Rolled: WILD", "WILD: \"%s\"", get(k, "status").c_str());
        CHECK(get(k, "state").find("\nwild=2\n") != std::string::npos, "the wildness is saved");
        E->set_param(k, "wild", "1"); trig(k, "dice");
        CHECK(get(k, "status") == "Rolled: new kit", "MEDIUM: \"%s\"", get(k, "status").c_str());
        /* USER kits: SAVE then a slot keeps the kit in <drive>/TB-1200 Presets; a slot brings it back */
        CHECK(get(k, "user_3") == "EMPTY 3", "slot empty: %s", get(k, "user_3").c_str());
        std::string kit_now = get(k, "pad1_name");
        E->set_param(k, "user_save", "1");
        E->set_param(k, "user_3", "1");
        CHECK(get(k, "user_3") == "USER 3" && get(k, "user_3_on") == "1" && get(k, "user_save") == "0", "saved to USER 3 (%s)", get(k, "status").c_str());
        bool saw_save = false; while (mpc_engine_changed(k, key, sizeof key)) saw_save |= !strcmp(key, "user_save");
        CHECK(saw_save, "SAVE going out is told to the host");
        std::vector<uint8_t> uf;
        CHECK(ld::read_file(root + "/TB-1200 Presets/kit3.txt", uf) && uf.size() > 20, "the kit file is beside VST2 Plugins");
        std::string ukit(uf.begin(), uf.end());
        CHECK(ukit.find("src=") == std::string::npos && ukit.find("\npad\t0\t") != std::string::npos, "a USER kit holds the pads, not the folders");
        trig(k, "generate");
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        void *k3 = E->create(plug.c_str());   /* another copy of the plugin sees the slot */
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        CHECK(get(k3, "user_3") == "USER 3", "another copy sees USER 3");
        E->set_param(k3, "user_3", "1");
        CHECK(get(k3, "pad1_name") == kit_now && get(k3, "status") == "KIT LOADED", "and loads it: %s (%s)", get(k3, "pad1_name").c_str(), get(k3, "status").c_str());
        E->set_param(k3, "user_5", "1");
        CHECK(get(k3, "status") == "USER 5 is empty", "an empty slot loads nothing");
        /* one touch on a drawn button arrives as two flips, on then straight back off (MPC One, 2026-11-14) */
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        while (mpc_engine_changed(k3, key, sizeof key)) {}
        E->set_param(k3, "sel_pad", "4");
        E->set_param(k3, "sel_lock", "1"); E->set_param(k3, "sel_lock", "0");
        CHECK(get(k3, "pad4_lock_on") == "1" && get(k3, "status") == "Pad 4 locked", "LOCK: one touch (two flips) stays locked");
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        E->set_param(k3, "sel_lock", "0"); E->set_param(k3, "sel_lock", "1");
        CHECK(get(k3, "pad4_lock_on") == "0" && get(k3, "status") == "Pad 4 unlocked", "LOCK: a second touch unlocks");
        E->set_param(k3, "user_save", "1"); E->set_param(k3, "user_save", "0");
        CHECK(get(k3, "user_save") == "1", "SAVE: one touch (two flips) stays armed");
        bool told = false; while (mpc_engine_changed(k3, key, sizeof key)) told |= !strcmp(key, "user_save");
        CHECK(told, "SAVE: the host is told it is still on");
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        E->set_param(k3, "user_6", "1");
        CHECK(get(k3, "user_6") == "USER 6" && get(k3, "status") == "KIT EXPORTED", "SAVE then an EMPTY slot saves the rolled kit (%s)", get(k3, "status").c_str());
        /* TYPE: AUTO, then one kind of sound at a time; the pad is rerolled to that kind */
        E->set_param(k3, "sel_pad", "1");
        trig(k3, "unlock_all");
        for (int i = 0; i < 30 && get(k3, "sel_type").compare(0, 4, "AUTO") != 0; i++) trig(k3, "sel_type_prev");
        CHECK(get(k3, "sel_type") == "AUTO: KICK", "TYPE on AUTO shows pad 1's usual sound (%s)", get(k3, "sel_type").c_str());
        trig(k3, "sel_type_next");
        CHECK(get(k3, "sel_type") == "KICK" && get(k3, "sel_cat_kick_on") == "1", "TYPE > KICK (%s)", get(k3, "sel_type").c_str());
        trig(k3, "sel_type_next");
        CHECK(get(k3, "sel_type") == "SNARE" && get(k3, "pad1_cat") == "snare", "TYPE > SNARE rerolls pad 1 to a snare (%s, %s, %s)", get(k3, "sel_type").c_str(), get(k3, "pad1_cat").c_str(), get(k3, "status").c_str());
        trig(k3, "sel_type_prev"); trig(k3, "sel_type_prev");
        CHECK(get(k3, "sel_type").compare(0, 4, "AUTO") == 0, "TYPE back to AUTO (%s)", get(k3, "sel_type").c_str());
        trig(k3, "sel_type_prev");
        CHECK(get(k3, "sel_type") == "OTHER", "TYPE wraps around (%s)", get(k3, "sel_type").c_str());
        E->destroy(k3);
        E->destroy(k);
    }
    /* ALL BREAKS latches (one touch is two flips) and NEW KIT fills from the breaks folder, one choke group.
     * RUN/STOP latches, cuts whatever is playing, and drops new notes until it is pressed again. */
    {
        std::string brk = root + "/breaks";
        ld::make_dirs(brk);
        ld::write_text(brk + "/brk1.wav", wav(12000, 530000));
        E->set_param(h, "state", ("LD1\nsrc=" + lib + "\nsrc2=" + brk + "\nexp=" + root + "/kits\n").c_str());
        CHECK(wait_for(h, "status", "16 SAMPLES"), "breaks folder is scanned: \"%s\"", get(h, "status").c_str());
        E->set_param(h, "all_breaks", "1"); E->set_param(h, "all_breaks", "0");
        CHECK(get(h, "all_breaks") == "1" && get(h, "status") == "All breaks: NEW KIT", "ALL BREAKS stays on (%s)", get(h, "status").c_str());
        bool told_b = false; char key[64]; while (mpc_engine_changed(h, key, sizeof key)) told_b |= !strcmp(key, "all_breaks");
        CHECK(told_b, "ALL BREAKS tells the host the light is still on");
        trig(h, "unlock_all");
        trig(h, "generate");
        CHECK(get(h, "status") == "KIT LOADED", "NEW KIT from breaks: \"%s\"", get(h, "status").c_str());
        int br = 0; for (int i = 1; i <= 16; i++) br += get(h, ("pad" + std::to_string(i) + "_cat").c_str()) == "breaks";
        CHECK(br == 16 && get(h, "pad1_choke") == "1" && get(h, "pad8_choke") == "1", "every pad is a break in one choke group (%d)", br);
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        E->set_param(h, "all_breaks", "0"); E->set_param(h, "all_breaks", "1");
        CHECK(get(h, "all_breaks") == "0", "ALL BREAKS turns off");
        trig(h, "generate");
        CHECK(get(h, "status") == "KIT LOADED" && get(h, "pad1_pill") == "KICK" && get(h, "pad1_choke") == "0", "NEW KIT is drums again (%s, choke %s)", get(h, "pad1_pill").c_str(), get(h, "pad1_choke").c_str());
        E->set_param(h, "sel_pad", "1");
        E->set_param(h, "sel_gain", "100");
        bool heard = false;
        for (int t = 0; t < 40 && !heard; t++) {
            uint8_t m[3] = {0x90, 0, 127}; E->midi(h, m, 3);
            heard = peak(h, 4) > 1000;
            if (!heard) std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        CHECK(heard, "a drum plays before stop");
        E->set_param(h, "run_stop", "1"); E->set_param(h, "run_stop", "0");
        CHECK(get(h, "run_stop") == "1" && get(h, "status") == "Stopped", "RUN/STOP stays on (%s)", get(h, "status").c_str());
        { uint8_t m[3] = {0x90, 0, 127}; E->midi(h, m, 3); }
        CHECK(peak(h, 6) == 0, "stopped: nothing plays");
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        E->set_param(h, "run_stop", "0"); E->set_param(h, "run_stop", "1");
        CHECK(get(h, "run_stop") == "0" && get(h, "status") == "Running", "RUN/STOP turns off");
        { uint8_t m[3] = {0x90, 0, 127}; E->midi(h, m, 3); }
        CHECK(peak(h, 6) > 1000, "pads play again");
    }
    E->destroy(h2);
    E->destroy(h);      /* joins the worker and scanner threads; ASan checks nothing leaks or races a freed buffer */
    std::string cmd = "rm -rf " + root; if (system(cmd.c_str())) {}
    printf(fails ? "FAILED (%d)\n" : "PASSED\n", fails);
    return fails ? 1 : 0;
}
