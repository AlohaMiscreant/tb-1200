/* TB 1200: the plugin engine. A 16-pad kit from one drum folder and an optional breaks folder.
 * A fork of PotentialKits, itself a fork of Lucky Dip (MIT). Playback and export are 12-bit.
 *
 * Threads and what they may touch:
 *   audio (render, usually midi)  only the lock-free pad buffers, pending triggers and the voices.
 *   UI (set_param/get_param)      the kit (pads[]), under `mu`; never a disk read of audio, never a scan.
 *   worker (one per instance)     decodes samples, writes exports; publishes buffers with an atomic swap.
 *   scanner (on demand)           walks the sample folders, then swaps in the new shared library.
 * Retired sample buffers are freed only after RETIRE_SECS, longer than the longest pad (MAX_FRAMES), so a voice
 * still reading an old buffer never sees it freed. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <pthread.h>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>
extern "C" {
#include "engine.h"       /* mpc-vst-plugins wrapper/engine.h, copied into vst/build/ by vst/build.sh */
}
#include "ld_audio.h"
#include "ld_core.h"
#include "ld_xpm.h"
#include "sp1200.h"
#include <math.h>
#include "../shared/looks/potential_theme.h"   /* the LOOK switch (parameter "theme") */
#include "../shared/potential_manual.h"        /* the MANUAL tab's page */

using namespace ld;

namespace {

const int RETIRE_SECS = 20;
const char *const STATE_MAGIC = "LD1";   /* Lucky Dip's state format, extended with "px" and "wild=" lines */
const int QUIET_MS = 3000, TWICE_MS = 400;   /* a project load replays tile and slot values: ignore taps for a moment */
const int NSTYLES = 9, NUSER = 8;

long long now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

/* KIT STYLES: what each pad draws from, its pitch, decay and choke group. Pads are the MPC's A01..A16 (A01 bottom left). */
struct StylePad { uint32_t pool; int pitch, decay, choke; };
#define B(c) (1u << (c))
const char *const STYLE_NAME[NSTYLES] = {"CLASSIC", "BOOM BAP", "LO-FI", "TRAP", "HOUSE", "DUSTY JAZZ", "PERCUSSION", "ELECTRO", "WEIRD"};
const StylePad STYLES[NSTYLES][NPADS] = {};
#undef B

/* the keys the engine changes by itself, told to the host by mpc_engine_changed() so the screen follows */
const char *const DIRTY_KEY[] = {"sel_pad", "sel_gain", "sel_pitch", "sel_decay", "sel_choke", "user_save", "wild",
                                 "pad1_gain", "pad2_gain", "pad3_gain", "pad4_gain", "pad5_gain", "pad6_gain", "pad7_gain", "pad8_gain",
                                 "pad9_gain", "pad10_gain", "pad11_gain", "pad12_gain", "pad13_gain", "pad14_gain", "pad15_gain", "pad16_gain",
                                 "all_breaks", "run_stop"};
enum { D_SEL = 0x1f, D_SAVE = 1 << 5, D_WILD = 1 << 6, D_GAINS = 0xffffu << 7, D_BREAKS = 1u << 23, D_RUN = 1u << 24 };

float shaped_gain(float g) {
    if (g < 0) g = 0;
    if (g > 2) g = 2;
    return g <= 1.f ? g * g : 1.f + (g - 1.f);
}
const int END_FADE_N = 360;
uint32_t start_at(uint32_t total, int start) {
    if (total < 2 || start <= 0) return 0;
    if (start > 100) start = 100;
    uint32_t a = (uint32_t)((double)(total - 1) * start / 100.0);
    return a + 2 < total ? a : total - 2;
}
uint32_t end_at(uint32_t total, int decay) {
    if (total < 2) return total;
    if (decay >= 100) return total;
    if (decay < 0) decay = 0;
    uint32_t n = (uint32_t)((double)total * decay / 100.0);
    if (n < 2) n = 2;
    return n > total ? total : n;
}
float end_env(uint32_t pos, uint32_t end) {
    if (end <= pos) return 0;
    uint32_t left = end - pos;
    if (left >= (uint32_t)END_FADE_N) return 1;
    float t = (float)left / (float)END_FADE_N;
    return 0.5f - 0.5f * cosf(3.14159265f * t);
}
int16_t clamp16(float v) { return (int16_t)(v > 32767.f ? 32767 : v < -32768.f ? -32768 : v); }
/* Drop-sample pitch, an end trim, then 12-bit colour. 44.1 kHz 16-bit stereo. */
void render_pad(const Pcm &in, const Pad &p, std::vector<int16_t> &out, int kit_pitch, int speed) {
    int semi = p.pitch + kit_pitch;
    if (semi > 24) semi = 24;
    if (semi < -24) semi = -24;
    double rate = pow(2.0, semi / 12.0);
    if (rate < 0.25) rate = 0.25;
    uint32_t total = in.frames();
    out.clear();
    if (total < 2) return;
    uint32_t a = start_at(total, p.start), b = end_at(total, p.decay);
    if (b < a + 2) b = a + 2;
    if (b > total) b = total;
    float g = shaped_gain(p.gain);
    Sp1200 sp; sp.set_speed(speed);
    out.reserve((size_t)((b - a) / rate + 2) * 2);
    for (double pos = a; pos < b; pos += rate) {
        uint32_t i0 = (uint32_t)pos;
        if (i0 >= total) break;
        float e = end_env(i0, b) * g;
        float l = in.lr[i0 * 2] * e, r = in.lr[i0 * 2 + 1] * e;
        sp.process(l, r);
        out.push_back(clamp16(l));
        out.push_back(clamp16(r));
    }
}


/* ---- the sample library, shared by every instance in the process ---- */
struct Shared {
    std::mutex mu;
    std::shared_ptr<Library> lib;            /* never null once initialised */
    std::string roots_sig;                   /* which roots the library was scanned from */
    bool scanning = false;
    size_t scan_files = 0;
    std::string prefs_path;
    Shared() : lib(new Library) { lib->rebuild(); }
};
Shared &shared() { static Shared &s = *new Shared; return s; }   /* never destroyed: a static destructor crashes at dlclose in the zig/libc++ build */

struct Config {
    ScanOpts scan;
    std::string export_dir;
    bool export_picked = false;
};

std::string trim(const std::string &s) {
    size_t a = 0, e = s.size();
    while (a < e && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while (e > a && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) e--;
    return s.substr(a, e - a);
}
bool is_dir(const std::string &p) { struct stat s; return stat(p.c_str(), &s) == 0 && S_ISDIR(s.st_mode); }
std::string auto_export_dir(const std::string &data_dir) {
    std::string force = "/media/az01-internal-sd/Expansions/Kits & Patterns";
    std::string live3 = "/nvme/MPC Documents";
    std::string drive = data_dir;
    for (int up = 0; up < 3; up++) { size_t sl = drive.find_last_of('/'); drive = sl == std::string::npos || sl == 0 ? std::string() : drive.substr(0, sl); }
    return is_dir(force) ? force : is_dir(live3) ? live3 + "/TB-1200" : !drive.empty() ? drive + "/TB-1200/Kits" : data_dir + "/kits";
}
bool auto_export_path(const std::string &p, const std::string &data_dir) {
    if (p.empty()) return true;
    if (p == "/media/az01-internal-sd/Expansions/Kits & Patterns") return true;
    if (p == "/nvme/MPC Documents" || p == "/nvme/MPC Documents/TB-1200") return true;
    if (p == data_dir + "/kits") return true;
    return p == auto_export_dir(data_dir);
}

/* The user's drives on any MPC OS standalone unit, from /proc/mounts: every writable disk filesystem (cards, USB sticks, the
 * internal drive) mounted under /media, /mnt, /run/media, /nvme or /sdcard, minus the system's own mounts. Force / Gen1: /media/<card>
 * and /media/az01-internal-sd (+ /sdcard); Live III / Gen2: /nvme (+ plugged-in sticks under /media). Two paths for one place (a
 * bind mount, /sdcard as a link) are kept once, by their real path. Without /proc/mounts the folders under /media are used. */
std::vector<std::string> user_drives() {
    static const char *const FS[] = {"vfat", "exfat", "ntfs", "ntfs3", "fuseblk", "ext4", "ext3", "ext2", "f2fs", "hfsplus", "msdos"};
    static const char *const SYS[] = {"acvs-synths", "az01-internal"};
    std::vector<std::string> out, real;
    auto add = [&](const std::string &d) {
        std::string b = base_name(d);
        for (size_t i = 0; i < sizeof SYS / sizeof *SYS; i++) if (b == SYS[i]) return;
        if (!is_dir(d)) return;
        char rp[4096];
        std::string r = realpath(d.c_str(), rp) ? std::string(rp) : d;
        for (size_t i = 0; i < real.size(); i++) if (real[i] == r) return;
        real.push_back(r); out.push_back(d);
    };
    FILE *f = fopen("/proc/mounts", "r");
    if (f) {
        char dev[512], mnt[1024], fs[64], opt[1024];
        while (fscanf(f, "%511s %1023s %63s %1023s %*d %*d", dev, mnt, fs, opt) == 4) {
            bool disk = false;
            for (size_t i = 0; i < sizeof FS / sizeof *FS; i++) if (!strcmp(fs, FS[i])) disk = true;
            if (!disk || strncmp(opt, "rw", 2) || (opt[2] && opt[2] != ',')) continue;
            std::string m;
            for (const char *c = mnt; *c; c++) {     /* /proc/mounts writes a space as \040 */
                if (c[0] == '\\' && c[1] >= '0' && c[1] <= '7' && c[2] && c[3]) { m += (char)strtol(std::string(c + 1, 3).c_str(), 0, 8); c += 3; }
                else m += *c;
            }
            if (m.compare(0, 7, "/media/") == 0 || m.compare(0, 5, "/mnt/") == 0 || m.compare(0, 11, "/run/media/") == 0 ||
                m == "/nvme" || m == "/sdcard")
                add(m);
        }
        fclose(f);
    }
    {   /* folders under /media that are not mount points themselves (older firmware links cards there) */
        DIR *d = opendir("/media");
        std::vector<std::string> v;
        if (d) { while (struct dirent *e = readdir(d)) if (e->d_name[0] != '.') v.push_back(std::string("/media/") + e->d_name); closedir(d); }
        std::sort(v.begin(), v.end());
        for (size_t i = 0; i < v.size(); i++) add(v[i]);
    }
    if (is_dir("/sdcard")) add("/sdcard");
    return out;
}

/* <data_dir>/tb1200.conf: one root, an optional breaks folder, and a save folder the user picked. */
Config load_config(const std::string &data_dir) {
    Config c;
    c.scan.skip_loops = true;
    c.scan.max_bytes = 2 * 1024 * 1024;
    bool picked = false;
    FILE *f = fopen((data_dir + "/tb1200.conf").c_str(), "r");
    if (f) {
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            std::string line_s = trim(line);
            if (line_s.empty() || line_s[0] == '#') continue;
            size_t eq = line_s.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim(line_s.substr(0, eq)), v = trim(line_s.substr(eq + 1));
            if (k == "root" && !v.empty() && c.scan.roots.size() < 2 && (c.scan.roots.empty() || c.scan.roots[0] != v)) c.scan.roots.push_back(v);
            else if (k == "breaks" && c.scan.breaks.empty()) c.scan.breaks = v;
            else if ((k == "breaks" || k == "breaks2") && !v.empty()) c.scan.breaks2 = v;
            else if (k == "export_dir" && !v.empty()) { c.export_dir = v; picked = true; }
        }
        fclose(f);
    }
    c.scan.skip_loops = true;
    c.scan.max_bytes = 2 * 1024 * 1024;
    if (c.export_dir.empty() || auto_export_path(c.export_dir, data_dir)) {
        c.export_picked = false;
        if (c.export_dir.empty()) c.export_dir = auto_export_dir(data_dir);
    } else c.export_picked = picked;
    return c;
}

std::string roots_signature(const ScanOpts &o) {
    std::string s;
    for (size_t i = 0; i < o.roots.size(); i++) s += o.roots[i] + "|";
    s += "b" + o.breaks + "|b2" + o.breaks2 + "|w1-4|";
    s += o.skip_loops ? "L2" : "L0";
    s += "m" + std::to_string((long long)o.max_bytes) + (o.classify_filenames ? "c1" : "c0") + "ty3";
    return s;
}

/* index cache: line 1 "roots=<signature>", then "<cat>\t<source>\t<path>" per sample */
bool load_cache(const std::string &path, const std::string &sig, Library &lib) {
    FILE *f = fopen(path.c_str(), "r");
    if (!f) return false;
    std::string line;
    char buf[4096];
    bool first = true, ok = false;
    while (fgets(buf, sizeof buf, f)) {
        line = trim(buf);
        if (first) { first = false; ok = line == "roots=" + sig; if (!ok) break; continue; }
        size_t a = line.find('\t');
        size_t b = a == std::string::npos ? a : line.find('\t', a + 1);
        if (b == std::string::npos) continue;
        Rec r;
        r.cat = atoi(line.substr(0, a).c_str());
        r.source = line.substr(a + 1, b - a - 1);
        r.path = line.substr(b + 1);
        if (r.cat >= 0 && r.cat < NCAT && !r.path.empty()) lib.recs.push_back(r);
    }
    fclose(f);
    return ok;
}
void save_cache(const std::string &path, const std::string &sig, const Library &lib) {
    std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f) return;
    fprintf(f, "roots=%s\n", sig.c_str());
    for (size_t i = 0; i < lib.recs.size(); i++)
        fprintf(f, "%d\t%s\t%s\n", lib.recs[i].cat, lib.recs[i].source.c_str(), lib.recs[i].path.c_str());
    fclose(f);
    rename(tmp.c_str(), path.c_str());
}
void load_prefs(const std::string &path, Library &lib) {
    FILE *f = fopen(path.c_str(), "r");
    if (!f) return;
    char buf[4096];
    while (fgets(buf, sizeof buf, f)) {
        std::string s = trim(buf);
        if (s.size() < 3 || s[1] != '\t') continue;
        if (s[0] == 'F') lib.favourites.insert(s.substr(2));
        else if (s[0] == 'R') lib.rejects.insert(s.substr(2));
    }
    fclose(f);
}
void save_prefs(const std::string &path, const Library &lib) {
    std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f) return;
    for (std::set<std::string>::const_iterator i = lib.favourites.begin(); i != lib.favourites.end(); ++i) fprintf(f, "F\t%s\n", i->c_str());
    for (std::set<std::string>::const_iterator i = lib.rejects.begin(); i != lib.rejects.end(); ++i) fprintf(f, "R\t%s\n", i->c_str());
    fclose(f);
    rename(tmp.c_str(), path.c_str());
}

std::string short_name(const std::string &path, size_t max) {
    std::string b = base_name(path);
    size_t d = b.find_last_of('.');
    if (d != std::string::npos && d > 0) b = b.substr(0, d);
    if (b.size() > max) b = b.substr(0, max - 1) + "~";
    return b;
}

const int SIZE_MB[] = {0, 1, 2, 5, 10, 20};
const int NSIZES = 6;

/* A folder choice: a location (0 = not set, then the folders directly under each card).
 * Drum library and breaks also keep a second location, loc2, chosen from that same list.
 * Save location still has one subfolder inside the chosen folder (0 = the whole location). */
struct FolderSel {
    std::vector<std::string> locs;                 /* [0] = "" */
    std::vector<std::vector<std::string> > subs;   /* subs[i][0] = "" (whole location); save location only */
    int loc = 0, sub = 0, loc2 = 0;
    FolderSel() { locs.assign(1, std::string()); subs.assign(1, std::vector<std::string>(1, std::string())); }
    std::string path() const {
        if (loc <= 0 || loc >= (int)locs.size()) return std::string();
        return sub > 0 && sub < (int)subs[loc].size() ? subs[loc][sub] : locs[loc];
    }
    std::string path2() const {
        if (loc2 <= 0 || loc2 >= (int)locs.size()) return std::string();
        return locs[loc2];
    }
    void set_path(const std::string &p) {
        loc = sub = 0;
        if (p.empty()) return;
        for (size_t i = 1; i < locs.size(); i++) {
            if (locs[i] == p) { loc = (int)i; return; }
            if (p.compare(0, locs[i].size() + 1, locs[i] + "/") == 0) {
                std::vector<std::string> &v = subs[i];
                size_t k = 0;
                while (k < v.size() && v[k] != p) k++;
                if (k == v.size()) v.push_back(p);
                loc = (int)i; sub = (int)k;
                return;
            }
        }
        locs.push_back(p); subs.push_back(std::vector<std::string>(1, std::string()));   /* a path from tb1200.conf, not found on the cards */
        loc = (int)locs.size() - 1;
    }
    void set_loc2(const std::string &p) {
        loc2 = 0;
        if (p.empty()) return;
        for (size_t i = 1; i < locs.size(); i++) if (locs[i] == p) { loc2 = (int)i; return; }
        locs.push_back(p); subs.push_back(std::vector<std::string>(1, std::string()));
        loc2 = (int)locs.size() - 1;
    }
    void step_loc(int d) { int n = (int)locs.size(); loc = ((loc + d) % n + n) % n; sub = 0; }
    void step_loc2(int d) { int n = (int)locs.size(); loc2 = ((loc2 + d) % n + n) % n; }
    void step_sub(int d) {
        int n = (int)subs[loc].size();
        sub = n <= 1 ? 0 : std::max(0, std::min(n - 1, sub + d));        /* no wrap: a long list has ends */
    }
};

struct Job { enum Type { LOAD, EXPORT } type; int pad; std::string path; Pad pads[NPADS]; std::string dir, name; bool link = false;
             int kit_pitch = 0, speed = 0; const Pcm *pcm[NPADS] = {0}; };

struct Retired { Pcm *p; std::chrono::steady_clock::time_point at; };

struct Inst {
    std::string data_dir;            /* <plugin folder>/data: the sample index, favourites, tb1200.conf */
    std::string plugin_dir;          /* the plugin's folder (the looks' skins) */
    pt_theme_t theme;                /* which look MPC loads next time: not part of the saved state */
    pm_manual_t manual;              /* the MANUAL tab's page */
    std::atomic<uint32_t> dirty{0};  /* DIRTY_KEY bits to tell the host */
    int reported_sel = -1;           /* the selection last told to the host (audio thread only) */
    std::atomic<int> wild{1};        /* ROLL: 0 MILD, 1 MEDIUM, 2 WILD */
    long long quiet_until = 0, tile_ms[NPADS], user_ms[NUSER];
    std::string user_dir;            /* <drive>/TB-1200 Presets: the USER kits */
    std::atomic<bool> user_armed{false};
    std::atomic<int> user_lit{-1};
    std::atomic<bool> user_has[NUSER];
    Config cfg;
    std::string sig, cache_path;
    std::vector<std::string> def_roots;                 /* the conf / card-layout defaults (source "Default") */
    std::string def_export;
    FolderSel src, src2, exp;                           /* drum library, breaks, save location */
    bool link_samples = false;
    int size_idx = 2;                                   /* 2 MB, locked. Every drum type uses this cap. */
    std::atomic<int> folder_set{0};
    std::atomic<int> kit_pitch{0};
    std::atomic<int> sp_speed{0};
    std::atomic<bool> sp_on{true};
    std::atomic<bool> all_breaks{false};     /* NEW KIT draws the BREAKS folder and chokes every pad together */
    std::atomic<bool> run_stop{false};       /* held: voices are cut and new notes are dropped */
    bool breaks_kit = false;                 /* the kit on the pads right now came from ALL BREAKS */

    std::mutex mu;                   /* pads[], status, export_name, sel, dup */
    Pad pads[NPADS];
    char loaded[NPADS];              /* 0 none, 1 playable, 2 failed to decode */
    float rms[NPADS];
    std::atomic<int> sel{0};            /* the selected pad (PAD EDIT page); follow moves it from the audio thread */
    pthread_t audio_tid; std::atomic<bool> audio_known{false};   /* the thread that calls render(): it must never block */
    std::atomic<uint32_t> lock_bits{0};              /* lock-free mirrors of pads[].locked / .pool for the "<key>_on" reads, which the */
    std::atomic<uint32_t> pool_bits[NPADS];          /* wrapper polls from the audio thread (and which must follow the selection) */
    std::atomic<bool> follow{true};     /* the selection follows the last pad played */
    bool prevent_dup = true;
    std::string status, export_name, banner_msg;
    long long banner_until = 0;
    uint32_t seed_ctr = 0;

    std::atomic<Pcm *> buf[NPADS];
    std::atomic<int> pending[NPADS]; /* note-on velocity waiting for the audio thread */
    struct Voice { const Pcm *p; double pos, rate, end; float amp, fade, cut; Sp1200 colour; } voice[NPADS];

    std::mutex jmu, gmu;             /* job queue; graveyard */
    std::condition_variable jcv;
    std::deque<Job> jobs;
    std::vector<Retired> grave;
    std::thread worker, scanner;
    volatile bool stop;

    Inst() : stop(false) {
        memset(loaded, 0, sizeof loaded);
        memset(&theme, 0, sizeof theme); memset(&manual, 0, sizeof manual);
        for (int i = 0; i < NPADS; i++) {
            pool_bits[i] = 0; rms[i] = 0; buf[i] = 0; pending[i] = 0; tile_ms[i] = 0;
            voice[i].p = 0; voice[i].pos = 0; voice[i].rate = 1; voice[i].end = 0; voice[i].amp = 0; voice[i].fade = 1; voice[i].cut = 1;
        }
        for (int i = 0; i < NUSER; i++) { user_has[i] = false; user_ms[i] = 0; }
    }

    void set_status(const std::string &s) { std::lock_guard<std::mutex> l(mu); status = s.substr(0, 63); }
    void flash_locked(const std::string &s) {   /* caller holds mu. The status window shows this, then goes back to the count. */
        status = s.substr(0, 63);
        banner_msg = status;
        banner_until = now_ms() + 3000;
    }
    uint32_t new_seed() {
        uint64_t t = (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count();
        uint32_t s = (uint32_t)(t ^ (t >> 32)) * 2654435761u + (++seed_ctr) * 40503u + (uint32_t)time(0);
        return s ? s : 1;
    }
    void retire(Pcm *p) {
        if (!p) return;
        std::lock_guard<std::mutex> l(gmu);
        Retired r; r.p = p; r.at = std::chrono::steady_clock::now();
        grave.push_back(r);
    }
    void reap(bool all) {
        std::lock_guard<std::mutex> l(gmu);
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        for (size_t i = 0; i < grave.size();) {
            if (all || now - grave[i].at > std::chrono::seconds(RETIRE_SECS)) { delete grave[i].p; grave.erase(grave.begin() + i); }
            else i++;
        }
    }
    void push(const Job &j) { { std::lock_guard<std::mutex> l(jmu); jobs.push_back(j); } jcv.notify_one(); }

    /* queue a decode for every pad whose sample isn't playable yet (caller holds mu) */
    void queue_loads_locked() {
        for (int i = 0; i < NPADS; i++) {
            if (!pads[i].has || loaded[i] != 0) continue;
            Job j; j.type = Job::LOAD; j.pad = i; j.path = pads[i].sample.path;
            push(j);
        }
    }
    /* the categories a pad slot draws from when nothing was chosen */
    static uint32_t default_mask(int pad) {
        uint32_t m = 0;
        std::vector<int> c = pool_cats(pad, 0);
        for (size_t k = 0; k < c.size(); k++) m |= 1u << c[k];
        return m;
    }
    /* "<key>_on" mirrors: the lock bits, and each pad's EFFECTIVE pool (its choice, else its slot's default) so the
     * category keys show what the selected pad draws from */
    void sync_mirrors_locked() {
        uint32_t lk = 0;
        for (int i = 0; i < NPADS; i++) { if (pads[i].locked) lk |= 1u << i; pool_bits[i] = pads[i].pool ? pads[i].pool : default_mask(i); }
        lock_bits = lk;
    }
    void drop_pad_locked(int i) {
        loaded[i] = 0; rms[i] = 0;
        retire(buf[i].exchange(0));
    }

    void worker_main() {
        for (;;) {
            Job j; bool have = false;
            {
                std::unique_lock<std::mutex> l(jmu);
                if (jobs.empty() && !stop) jcv.wait_until(l, std::chrono::system_clock::now() + std::chrono::seconds(2));   /* not wait_for: libc++ makes that pthread_cond_clockwait (glibc 2.30, newer than the Force) */
                if (stop) return;
                if (!jobs.empty()) { j = jobs.front(); jobs.pop_front(); have = true; }
            }
            reap(false);
            if (!have) continue;
            if (j.type == Job::LOAD) do_load(j); else do_export(j);
        }
    }
    void do_load(const Job &j) {
        Pcm *p = new Pcm;
        bool ok = decode(j.path, *p);
        std::lock_guard<std::mutex> l(mu);
        if (!pads[j.pad].has || pads[j.pad].sample.path != j.path) { delete p; return; }   /* superseded */
        if (!ok) { delete p; loaded[j.pad] = 2; return; }
        rms[j.pad] = p->rms;
        retire(buf[j.pad].exchange(p));
        loaded[j.pad] = 1;
    }
    void do_export(const Job &j) {
        /* a pad with PITCH, DECAY or GAIN changed is written as you hear it (copy mode); linked kits keep the originals,
         * with PITCH as the program's tune. CHOKE becomes the program's mute group either way. */
        std::vector<int16_t> heard[NPADS];
        const std::vector<int16_t> *rendered[NPADS] = {0};
        for (int i = 0; i < NPADS; i++) {
            const Pad &p = j.pads[i];
            if (!p.has || !j.pcm[i]) continue;
            /* 1.1.1: the MPC loads only WAVs beside a program, so an MP3 pad is always written as a WAV (as heard), even
             * in a linked kit */
            bool mp3 = is_mp3(p.sample.path);
            bool plain = p.pitch == 0 && j.kit_pitch == 0 && p.decay >= 100 && p.start == 0 && fabsf(p.gain - 1.0f) < 0.005f;
            if (!mp3 && (j.link || plain)) continue;
            render_pad(*j.pcm[i], p, heard[i], j.kit_pitch, j.speed);
            if (!heard[i].empty()) rendered[i] = &heard[i];
        }
        ExportResult r = export_xpm(j.dir, j.name, j.pads, j.link, rendered);
        std::lock_guard<std::mutex> l(mu);
        if (r.ok) { export_name = j.name; flash_locked("KIT EXPORTED"); }
        else status = "Export failed";
        if (!r.ok) fprintf(stderr, "potentialkits: export failed: %s\n", r.error.c_str());
        for (size_t i = 0; i < r.warnings.size(); i++) fprintf(stderr, "potentialkits: export: %s\n", r.warnings[i].c_str());
    }

    /* ---- settings: folder choices ---- */
    static void subdirs(const std::string &d, std::vector<std::string> &out) {
        DIR *dp = opendir(d.c_str());
        if (!dp) return;
        std::vector<std::string> n;
        while (struct dirent *e = readdir(dp)) if (e->d_name[0] != '.') n.push_back(e->d_name);
        closedir(dp);
        std::sort(n.begin(), n.end());
        for (size_t i = 0; i < n.size(); i++) if (is_dir(d + "/" + n[i])) out.push_back(d + "/" + n[i]);
    }
    /* what a person might pick: the folders directly under each card and the top level of /sdcard, each with its own
     * subfolders (so each pack inside Expansions is a second-level choice, not one more step in a flat list) */
    static void discover_dirs(std::vector<std::string> &locs, std::vector<std::vector<std::string> > &subs) {
        std::vector<std::string> top;
        std::vector<std::string> drives = user_drives();
        for (size_t c = 0; c < drives.size(); c++) {
            std::vector<std::string> v;
            subdirs(drives[c], v);
            for (size_t i = 0; i < v.size(); i++) {      /* plugin, system and recycle folders are not sample places */
                std::string nm = base_name(v[i]);
                if (nm == "VST2 Plugins" || nm.compare(0, 6, "Synths") == 0 || nm == "MPC-backup" || nm[0] == '$' ||
                    nm == "System Volume Information" || nm == "lost+found") continue;
                top.push_back(v[i]);
            }
        }
        locs.assign(1, std::string()); subs.assign(1, std::vector<std::string>(1, std::string()));
        for (size_t i = 0; i < top.size() && i < 60; i++) {
            locs.push_back(top[i]);
            std::vector<std::string> v(1, std::string());
            std::vector<std::string> kids;
            subdirs(top[i], kids);
            if (kids.size() > 500) kids.resize(500);
            v.insert(v.end(), kids.begin(), kids.end());
            subs.push_back(v);
        }
    }
    /* run on the scanner thread (it walks directories): installs the lists, keeping the folders already chosen */
    void install_folder_lists(const std::vector<std::string> &locs, const std::vector<std::vector<std::string> > &subs) {
        std::lock_guard<std::mutex> l(mu);
        std::string cs = src.path(), c2 = src2.path(), ce = exp.path();
        std::string csb = src.path2(), c2b = src2.path2();
        src.locs = src2.locs = exp.locs = locs; src.subs = src2.subs = exp.subs = subs;
        src.set_path(cs); src2.set_path(c2); exp.set_path(ce);
        src.set_loc2(csb); src2.set_loc2(c2b);
    }
    FolderSel &folder_of(int which) { return which >= 4 ? src2 : which >= 2 ? exp : src; }
    static bool second_lib(int which) { return which == 1 || which == 5; }   /* the box beside DRUM LIBRARY and BREAKS */
    void apply_folders_locked() {
        std::string sp = src.path(), sb = src.path2(), bp = src2.path(), bb = src2.path2(), ep = exp.path();
        cfg.scan.roots.clear();
        if (!sp.empty()) cfg.scan.roots.push_back(sp);
        if (!sb.empty() && sb != sp) cfg.scan.roots.push_back(sb);
        cfg.scan.breaks = bp;
        cfg.scan.breaks2 = (!bb.empty() && bb != bp) ? bb : std::string();
        cfg.export_dir = ep.empty() ? def_export : ep;
        cfg.scan.skip_loops = true;
        cfg.scan.max_bytes = 2 * 1024 * 1024;
        size_idx = 2;
        link_samples = false;
        folder_set = cfg.scan.roots.empty() ? 0 : 1;
    }
    /* A location as a person reads it: "<drive> / <path>" (Internal = the Live III's drive, Internal SD = the Force's, a card or
     * stick by its name); a long one keeps its end. */
    static std::string folder_label(const std::string &p, const char *dflt, size_t max) {
        if (p.empty()) return dflt;
        static const char *const pre[][2] = {{"/nvme", "Internal"}, {"/media/az01-internal-sd", "Internal SD"}, {"/sdcard", "SD card"}};
        std::string drive, rest;
        for (size_t i = 0; i < sizeof pre / sizeof *pre && drive.empty(); i++) {
            size_t n = strlen(pre[i][0]);
            if (p.compare(0, n, pre[i][0]) == 0 && (p.size() == n || p[n] == '/')) { drive = pre[i][1]; rest = p.size() > n ? p.substr(n + 1) : ""; }
        }
        if (drive.empty() && p.compare(0, 7, "/media/") == 0) {
            size_t e = p.find('/', 7);
            drive = p.substr(7, e == std::string::npos ? std::string::npos : e - 7);
            rest = e == std::string::npos ? "" : p.substr(e + 1);
        }
        if (drive.empty()) { drive = ""; rest = p[0] == '/' ? p.substr(1) : p; }
        std::vector<std::string> parts;
        if (!drive.empty()) parts.push_back(drive);
        for (size_t a = 0; a <= rest.size();) {
            size_t b = rest.find('/', a);
            if (b == std::string::npos) b = rest.size();
            if (b > a) parts.push_back(rest.substr(a, b - a));
            a = b + 1;
        }
        std::string s;
        for (size_t i = 0; i < parts.size(); i++) s += (i ? " / " : "") + parts[i];
        if (s.size() <= max || parts.size() < 2) return s.size() <= max ? s : "~" + s.substr(s.size() - (max - 1));
        /* too long: the drive, "...", and as many of the deepest folders as fit */
        std::string tail = parts.back();
        for (size_t i = parts.size() - 1; i-- > 1;) {
            std::string t = parts[i] + " / " + tail;
            if (parts[0].size() + 7 + t.size() > max) break;
            tail = t;
        }
        s = parts[0] + " / ... / " + tail;
        return s.size() <= max ? s : "~" + s.substr(s.size() - (max - 1));
    }
    static std::string sub_label(const FolderSel &f) {
        if (f.loc <= 0) return "";
        if (f.sub <= 0) return "(whole folder)";
        std::string pre = std::to_string(f.sub) + "/" + std::to_string(f.subs[f.loc].size() - 1) + " ";
        std::string nm = base_name(f.subs[f.loc][f.sub]);
        size_t room = 23 > pre.size() ? 23 - pre.size() : 1;
        if (nm.size() > room) nm = nm.substr(0, room - 1) + "~";
        return pre + nm;
    }
    /* which: 0 drum library, 1 second drum library, 2 save location, 3 folder inside it, 4 breaks, 5 second breaks library */
    int folder_count_locked(int which) {
        FolderSel &f = folder_of(which);
        if (second_lib(which) || which % 2 == 0) return (int)f.locs.size();
        return (int)f.subs[f.loc].size();
    }
    int folder_cur_locked(int which) {
        FolderSel &f = folder_of(which);
        if (second_lib(which)) return f.loc2;
        return which % 2 == 0 ? f.loc : f.sub;
    }
    std::string folder_item_locked(int which, int i) {
        FolderSel &f = folder_of(which);
        if (i < 0 || i >= folder_count_locked(which)) return "";
        if (second_lib(which) || which % 2 == 0) return folder_label(f.locs[i], "NOT SET", second_lib(which) ? 22 : 34);
        return i == 0 ? std::string("(whole folder)") : base_name(f.subs[f.loc][i]);
    }
    void pick_folder(int which, int i) {
        std::lock_guard<std::mutex> l(mu);
        FolderSel &f = folder_of(which);
        if (i < 0 || i >= folder_count_locked(which)) return;
        if (second_lib(which)) f.loc2 = i;
        else if (which % 2 == 0) { f.loc = i; f.sub = 0; }
        else f.sub = i;
        apply_folders_locked();
        status = which >= 4 ? "Also set: 'RESCAN'" : which >= 2 ? "Export folder set" : "Source set: 'RESCAN'";
    }
    void step_folder(int which, int d) {
        std::lock_guard<std::mutex> l(mu);
        FolderSel &f = folder_of(which);
        if (second_lib(which)) f.step_loc2(d);
        else if (which % 2 == 0) f.step_loc(d);
        else f.step_sub(d);
        apply_folders_locked();
        status = which >= 4 ? "Also set: 'RESCAN'" : which >= 2 ? "Export folder set" : "Source set: 'RESCAN'";
    }

    /* ---- library ---- */
    /* A scan request while one of ours is running is queued, not dropped: a project load sets the saved source right
     * after create() started the first scan, and the library must end up matching it. */
    std::mutex smu;
    bool scan_active = false, again = false, again_force = false;
    void start_scan(bool force) {
        Shared &sh = shared();
        ScanOpts opts;
        { std::lock_guard<std::mutex> l(mu); opts = cfg.scan; }
        std::string sg = roots_signature(opts);
        /* No drum folder yet: still walk the drives so the SETUP arrows have something to step, but do not scan and do
         * not claim the shared library (a second instance must not wipe one that is already loaded). */
        bool idle = opts.roots.empty() && !force;
        if (idle) set_status("STANDBY");
        {
            std::lock_guard<std::mutex> l(smu);
            if (scan_active) { again = true; again_force = again_force || force; return; }
        }
        bool quiet = false, claimed = false;
        if (idle) quiet = true;
        else {
            std::lock_guard<std::mutex> l(sh.mu);
            quiet = !force && sh.lib && !sh.lib->recs.empty() && sg == sh.roots_sig;
            if (!quiet) {
                if (sh.scanning) return;          /* another instance is scanning; its result is shared */
                sh.scanning = true; sh.scan_files = 0; claimed = true;
            }
        }
        if (scanner.joinable()) scanner.join();
        { std::lock_guard<std::mutex> l(smu); scan_active = true; again = false; again_force = false; }
        if (!quiet) set_status("Scanning...");
        scanner = std::thread([this, force, opts, sg, quiet, claimed] { scan_main(force, opts, sg, quiet, claimed); });
    }
    void scan_pass(bool force, const ScanOpts &opts, const std::string &sig) {
        Shared &sh = shared();
        if (opts.roots.empty()) return;
        std::shared_ptr<Library> nl(new Library);
        bool cached = !force && load_cache(cache_path, sig, *nl);
        if (!cached) {
            nl->recs.clear();
            Classifier cl;
            ScanStats st;
            scan_library(opts, cl, nl->recs, st, &stop);
            if (!stop) save_cache(cache_path, sig, *nl);
        }
        nl->rebuild();
        std::lock_guard<std::mutex> l(sh.mu);
        if (!stop) {
            load_prefs(sh.prefs_path, *nl);
            sh.lib = nl; sh.roots_sig = sig;
        }
    }
    void scan_main(bool force, ScanOpts opts, std::string sig, bool quiet, bool claimed) {
        { std::vector<std::string> l; std::vector<std::vector<std::string> > sb; discover_dirs(l, sb); install_folder_lists(l, sb); }
        for (;;) {
            if (!quiet) scan_pass(force, opts, sig);
            bool cont = false;
            {
                std::lock_guard<std::mutex> l(smu);
                if (!stop && again) {
                    again = false; force = again_force; again_force = false; cont = true;
                } else scan_active = false;
            }
            if (!cont) break;
            { std::lock_guard<std::mutex> l2(mu); opts = cfg.scan; }
            sig = roots_signature(opts);
            {
                Shared &sh = shared();
                std::lock_guard<std::mutex> l(sh.mu);
                quiet = !force && sh.lib && !sh.lib->recs.empty() && (opts.roots.empty() || sig == sh.roots_sig);
                if (!quiet && !opts.roots.empty() && !sh.scanning) { sh.scanning = true; sh.scan_files = 0; claimed = true; }
            }
            if (!quiet) set_status("Scanning...");
        }
        /* An idle pass (no drum folder) never set sh.scanning. Clearing it here would cancel another instance's scan. */
        bool idle = opts.roots.empty() && !force;
        Shared &sh = shared();
        std::string msg;
        {
            std::lock_guard<std::mutex> l(sh.mu);
            if (claimed) sh.scanning = false;
            if (opts.roots.empty()) msg = "STANDBY";
            else msg = sh.lib->recs.empty() ? "No samples found" : std::to_string(sh.lib->recs.size()) + " SAMPLES";
        }
        if (!stop && !idle) set_status(msg);
    }

    /* ---- kit actions (UI thread) ---- */
    void generate() {
        Shared &sh = shared();
        uint32_t seed = new_seed();
        AssignResult r;
        bool breaks = all_breaks.load();
        {
            std::lock_guard<std::mutex> l(sh.mu);
            std::lock_guard<std::mutex> l2(mu);
            if (sh.lib->recs.empty()) { status = sh.scanning ? "Scanning..." : "No samples found"; return; }
            if (breaks && sh.lib->by_cat[C_BREAKS].empty()) { status = "No breaks found"; return; }
            std::string before[NPADS];
            for (int i = 0; i < NPADS; i++) before[i] = pads[i].has ? pads[i].sample.path : "";
            uint32_t saved_pool[NPADS];
            if (breaks) {
                for (int i = 0; i < NPADS; i++) {
                    saved_pool[i] = pads[i].pool;
                    if (!pads[i].locked) pads[i].pool = 1u << C_BREAKS;
                }
            } else if (breaks_kit) {
                for (int i = 0; i < NPADS; i++) if (!pads[i].locked) pads[i].choke = 0;
                breaks_kit = false;
                dirty |= D_SEL;
            }
            r = assign_kit(pads, *sh.lib, seed, prevent_dup);
            if (breaks) {
                for (int i = 0; i < NPADS; i++) {
                    pads[i].pool = saved_pool[i];
                    if (!pads[i].locked && pads[i].has && pads[i].sample.cat == C_BREAKS) pads[i].choke = 1;
                }
                breaks_kit = true;
                dirty |= D_SEL;
            }
            for (int i = 0; i < NPADS; i++)
                if (pads[i].has && pads[i].sample.path != before[i]) drop_pad_locked(i);
            queue_loads_locked();
            if (r.unresolved < NPADS) {
                status = "KIT LOADED";
                banner_msg = status;
                banner_until = now_ms() + 3000;
            } else status = breaks ? "No breaks found" : "No samples found";
        }
    }
    void reroll(int i) {
        Shared &sh = shared();
        std::lock_guard<std::mutex> l(sh.mu);
        std::lock_guard<std::mutex> l2(mu);
        if (pads[i].locked) { status = "Pad " + std::to_string(i + 1) + " is locked"; return; }
        if (sh.lib->recs.empty()) { status = "No samples found"; return; }
        std::string before = pads[i].has ? pads[i].sample.path : "";
        if (reroll_pad(pads, i, *sh.lib, new_seed(), prevent_dup)) {
            if (pads[i].sample.path != before) drop_pad_locked(i);
            queue_loads_locked();
            status = "Pad " + std::to_string(i + 1) + " rerolled";
        } else status = "No sample for pad " + std::to_string(i + 1);
    }
    void clear_pad(int i) {
        std::lock_guard<std::mutex> l(mu);
        if (pads[i].locked) { status = "Pad " + std::to_string(i + 1) + " is locked"; return; }
        pads[i].has = false; pads[i].sample.path.clear();
        drop_pad_locked(i);
        status = "Pad " + std::to_string(i + 1) + " cleared";
    }
    void clear_all() {
        std::lock_guard<std::mutex> l(mu);
        for (int i = 0; i < NPADS; i++) if (!pads[i].locked) { pads[i].has = false; pads[i].sample.path.clear(); drop_pad_locked(i); }
        status = "Cleared";
    }
    void unlock_all() {
        std::lock_guard<std::mutex> l(mu);
        for (int i = 0; i < NPADS; i++) pads[i].locked = false;
        sync_mirrors_locked();
        status = "Unlocked all";
    }
    void normalise() {
        dirty |= D_GAINS;
        std::lock_guard<std::mutex> l(mu);
        float g[NPADS], r[NPADS];
        for (int i = 0; i < NPADS; i++) r[i] = pads[i].has && loaded[i] == 1 ? rms[i] : 0.0f;
        match_gains(r, g);
        for (int i = 0; i < NPADS; i++) pads[i].gain = g[i];
        status = "Levels matched";
    }
    void do_export_req() {
        std::lock_guard<std::mutex> l(mu);
        Job j; j.type = Job::EXPORT; j.pad = 0;
        int n = 0;
        for (int i = 0; i < NPADS; i++) { j.pads[i] = pads[i]; n += pads[i].has; j.pcm[i] = loaded[i] == 1 ? buf[i].load() : 0; }
        if (!n) { status = "Nothing to export"; return; }
        time_t t = time(0); struct tm tmv;
        localtime_r(&t, &tmv);
        char nm[48];
        strftime(nm, sizeof nm, "TB 1200-%m%d-%H%M%S", &tmv);
        j.name = nm; j.dir = cfg.export_dir; j.link = false;
        j.kit_pitch = kit_pitch.load(); j.speed = sp_speed.load();
        push(j);
        status = "Exporting...";
    }
    void favourite_reject(int i, bool reject) {
        Shared &sh = shared();
        std::string path;
        { std::lock_guard<std::mutex> l(mu); if (!pads[i].has) return; path = pads[i].sample.path; }
        std::lock_guard<std::mutex> l(sh.mu);
        /* mutually exclusive per sample, as in the web UI */
        sh.lib->favourites.erase(path); sh.lib->rejects.erase(path);
        (reject ? sh.lib->rejects : sh.lib->favourites).insert(path);
        save_prefs(sh.prefs_path, *sh.lib);
        std::lock_guard<std::mutex> l2(mu);
        status = reject ? "Rejected" : "Favourited";
    }
    void trigger(int pad, int vel) {
        if (pad < 0 || pad >= NPADS) return;
        pending[pad] = vel;
        if (follow.load()) sel = pad;       /* lock-free: this runs on the audio thread */
    }

    /* ---- PotentialKits: styles, ROLL, the selected pad's sound, USER kits ---- */
    void mark_pads_dirty() { dirty |= D_SEL | D_GAINS; }
    /* TYPE (KIT page): what the selected pad draws from, one tap at a time. AUTO is the pad's own default (a kick on
     * A01, a snare on A02 ...); every other step is one kind of sound. The pad then gets a new sample of that kind
     * (unless it is locked). The POOL page's mix-and-match keys are gone from the screen; their params still work. */
    static const int *type_order(int *count) {
        static const int T[] = {-1, C_KICK, C_SNARE, C_CLAP, C_RIM, C_TOM, C_CLOSED_HAT, C_OPEN_HAT, C_HAT, C_CRASH, C_RIDE,
                                C_PERC, C_BELL, C_STAB, C_FX, C_BASS, C_INSTRUMENT, C_BREAKS, C_OTHER};
        *count = (int)(sizeof T / sizeof T[0]);
        return T;
    }
    static int type_index(uint32_t pool) {     /* where a pad's pool sits in type_order: 0 AUTO, -1 a mix */
        int n; const int *T = type_order(&n);
        if (!pool) return 0;
        for (int i = 1; i < n; i++) if (pool == 1u << T[i]) return i;
        return -1;
    }
    void step_type(int dir) {
        int i = sel, n; const int *T = type_order(&n);
        bool locked;
        {
            std::lock_guard<std::mutex> l(mu);
            int at = type_index(pads[i].pool);
            if (at < 0) at = 0;
            at = ((at + dir) % n + n) % n;
            pads[i].pool = T[at] < 0 ? 0 : 1u << T[at];
            sync_mirrors_locked();
            locked = pads[i].locked;
        }
        if (locked) set_status("Pad " + std::to_string(i + 1) + " locked: unlock it");
        else { reroll(i); trigger(i, 100); }
        dirty |= D_SEL;
    }
    static std::string type_label(const Pad &p, int pad) {
        if (!p.pool) {
            uint32_t d = default_mask(pad);
            for (int k = 0; k < NCAT; k++) if ((d >> k) & 1) return std::string("AUTO: ") + CAT_SHORT[k] + ((d & ~(1u << k)) ? "+" : "");
            return "AUTO";
        }
        int first = -1, cnt = 0;
        for (int k = 0; k < NCAT; k++) if ((p.pool >> k) & 1) { if (first < 0) first = k; cnt++; }
        return first < 0 ? "AUTO" : std::string(CAT_SHORT[first]) + (cnt > 1 ? " MIX" : "");
    }
    void apply_style(int) {
        generate();
        mark_pads_dirty();
    }
    void roll() {
        Shared &sh = shared();
        uint32_t seed = new_seed();
        Rng rng(seed);
        int w = wild.load();
        std::string msg;
        {
            std::lock_guard<std::mutex> l(sh.mu);
            std::lock_guard<std::mutex> l2(mu);
            if (sh.lib->recs.empty()) { status = sh.scanning ? "Scanning..." : "No samples found"; return; }
            std::string before[NPADS];
            for (int i = 0; i < NPADS; i++) before[i] = pads[i].has ? pads[i].sample.path : "";
            if (w == 0) {          /* MILD: up to four unlocked pads get a new sample from their own pools */
                std::vector<int> open;
                for (int i = 0; i < NPADS; i++) if (!pads[i].locked) open.push_back(i);
                for (int n = 0; n < 4 && !open.empty(); n++) {
                    size_t k = (size_t)(rng.next() * open.size());
                    reroll_pad(pads, open[k], *sh.lib, new_seed(), prevent_dup);
                    open.erase(open.begin() + k);
                }
                msg = "Rolled: a few pads";
            } else {
                if (w == 2) {      /* WILD: another style's pools, the top row from any two sounds */
                    int st = 1 + (int)(rng.next() * (NSTYLES - 1));
                    for (int i = 0; i < NPADS; i++) if (!pads[i].locked) { pads[i].pool = STYLES[st][i].pool; pads[i].choke = STYLES[st][i].choke; }
                    for (int i = 12; i < NPADS; i++)
                        if (!pads[i].locked) pads[i].pool = (1u << (int)(rng.next() * NCAT)) | (1u << (int)(rng.next() * NCAT));
                }
                int span = w == 2 ? 7 : 2;
                for (int i = 0; i < NPADS; i++) {
                    if (pads[i].locked) continue;
                    pads[i].pitch = rng.next() < (w == 2 ? 0.5 : 0.33) ? (int)floor(rng.next() * (2 * span + 1)) - span : 0;
                    pads[i].decay = rng.next() < (w == 2 ? 0.5 : 0.25) ? 40 + (int)(rng.next() * 60) : 100;
                }
                assign_kit(pads, *sh.lib, seed, prevent_dup);
                sync_mirrors_locked();
                msg = w == 2 ? "Rolled: WILD" : "Rolled: new kit";
            }
            for (int i = 0; i < NPADS; i++)
                if (pads[i].has && pads[i].sample.path != before[i]) drop_pad_locked(i);
            queue_loads_locked();
            status = msg;
        }
        mark_pads_dirty();
    }
    /* One touch on a drawn button reaches the plugin as two flips 30 to 140 ms apart (on, then straight back off: the
     * MPC One, 2026-11-14): LOCK showed * for a moment and unlocked, SAVE disarmed before the slot tap, the POOL keys did
     * nothing. A change of the same switch within TWICE_MS of the last one is that second flip and is ignored; the host
     * is told the real value again (the wrapper's "<key>_on" poll for LOCK, a change report for SAVE). */
    std::map<std::string, long long> flip_ms;
    bool flip_ok(const char *key) {
        long long t = now_ms(), &last = flip_ms[key];
        if (last && t - last < TWICE_MS) return false;
        last = t;
        return true;
    }
    bool tap_ok(long long *last) {           /* a tile or slot tap: not during a project load, not twice in one touch */
        long long t = now_ms();
        if (t < quiet_until || t - *last < TWICE_MS) return false;
        *last = t;
        return true;
    }
    void tile_tap(int i) {
        if (!tap_ok(&tile_ms[i])) return;
        sel = i;
        trigger(i, 100);
        dirty |= D_SEL;
    }
    /* USER kits: the kit (pads, locks, pools, gains, pitch, decay, choke), not the folders or library settings */
    std::string user_path(int n) const { return user_dir.empty() ? std::string() : user_dir + "/kit" + std::to_string(n + 1) + ".txt"; }
    void refresh_user() {
        for (int n = 0; n < NUSER; n++) { struct stat st; user_has[n] = !user_dir.empty() && stat(user_path(n).c_str(), &st) == 0 && st.st_size > 0; }
    }
    std::map<int, std::string> user_mem;    /* without a folder (a computer test): the kits live in memory */
    void user_tap(int n) {
        if (!tap_ok(&user_ms[n])) return;
        refresh_user();
        if (user_armed.exchange(false)) {
            dirty |= D_SAVE;
            std::string kit = get_state(true);
            bool ok;
            if (user_dir.empty()) { user_mem[n] = kit; ok = true; }
            else {
                make_dirs(user_dir);
                std::string pth = user_path(n), tmp = pth + ".tmp";
                ok = write_text(tmp, kit) && rename(tmp.c_str(), pth.c_str()) == 0;
                if (!ok) remove(tmp.c_str());
            }
            user_has[n] = ok || user_has[n].load();
            if (ok) user_lit = n;
            set_status(ok ? "KIT EXPORTED" : "Could not save the kit");
            if (ok) {
                std::lock_guard<std::mutex> l(mu);
                banner_msg = "KIT EXPORTED";
                banner_until = now_ms() + 3000;
            }
            return;
        }
        std::string kit;
        if (user_dir.empty()) { std::map<int, std::string>::iterator it = user_mem.find(n); if (it != user_mem.end()) kit = it->second; }
        else {
            FILE *f = fopen(user_path(n).c_str(), "rb");
            if (f) { char b[4096]; size_t r; while ((r = fread(b, 1, sizeof b, f)) > 0) kit.append(b, r); fclose(f); }
        }
        if (kit.empty()) { set_status("USER " + std::to_string(n + 1) + " is empty"); return; }
        { std::lock_guard<std::mutex> l(mu); set_state_locked(kit.c_str()); }
        user_lit = n;
        set_status("KIT LOADED");
        { std::lock_guard<std::mutex> l(mu); banner_msg = "KIT LOADED"; banner_until = now_ms() + 3000; }
        mark_pads_dirty();
    }

    /* ---- state ---- */
    std::string get_state(bool kit_only = false) {
        std::lock_guard<std::mutex> l(mu);
        std::string s = std::string(STATE_MAGIC) + "\n";
        if (!kit_only)
            s += "sel=" + std::to_string(sel.load()) + "\nfollow=1\ndup=1\n" +
                 "src=" + src.path() + "\nsrcb=" + src.path2() + "\nsrc2=" + src2.path() + "\nsrc2b=" + src2.path2() + "\nexp=" + exp.path() + "\nlink=0" +
                 "\nloops=1\nsize=2\nsp=1\nwild=" + std::to_string(wild.load()) + "\n";
        for (int i = 0; i < NPADS; i++) {   /* pitch, decay and choke first: short, and never dropped for a long path */
            char px[64];
            snprintf(px, sizeof px, "px\t%d\t%d\t%d\t%d\t%d\n", i, pads[i].pitch, pads[i].decay, pads[i].choke, pads[i].start);
            s += px;
        }
        for (int i = 0; i < NPADS; i++) {
            const Pad &p = pads[i];
            char head[96];
            snprintf(head, sizeof head, "pad\t%d\t%d\t%u\t%d\t%.3f\t", i, p.locked ? 1 : 0, (unsigned)p.pool, p.has ? p.sample.cat : 0, p.gain);
            std::string line = std::string(head) + (p.has ? p.sample.path : "") + "\n";
            if (s.size() + line.size() > 7800) break;     /* the host's chunk buffer is 8 KiB: later pads are dropped, never half-written */
            s += line;
        }
        return s;
    }
    void set_state(const char *text) {
        quiet_until = now_ms() + QUIET_MS;   /* a project: the tile and slot values it replays are not taps */
        std::string want;
        {
            std::lock_guard<std::mutex> l(mu);
            set_state_locked(text);
            if (folders_changed) { folders_changed = false; apply_folders_locked(); want = roots_signature(cfg.scan); }
        }
        if (want.empty()) return;
        bool differs;
        { Shared &sh = shared(); std::lock_guard<std::mutex> l(sh.mu); differs = sh.roots_sig != want; }   /* never both locks at once */
        if (differs) start_scan(false);              /* the saved source is not the library now loaded */
    }
    bool folders_changed = false;
    void set_state_locked(const char *text) {
        std::string s = text;
        size_t pos = 0;
        bool first = true, saw_folders = false, saw_srcb = false, saw_src2b = false;
        while (pos < s.size()) {
            size_t e = s.find('\n', pos);
            if (e == std::string::npos) e = s.size();
            std::string line = s.substr(pos, e - pos);
            pos = e + 1;
            if (first) { first = false; if (line != STATE_MAGIC) return; continue; }
            if (line.compare(0, 4, "sel=") == 0) sel = std::max(0, std::min(NPADS - 1, atoi(line.c_str() + 4)));
            else if (line.compare(0, 7, "follow=") == 0) follow = true;
            else if (line.compare(0, 4, "dup=") == 0) prevent_dup = true;
            else if (line.compare(0, 6, "src2b=") == 0) { src2.set_loc2(line.substr(6)); saw_src2b = saw_folders = true; }
            else if (line.compare(0, 5, "src2=") == 0) { src2.set_path(line.substr(5)); saw_folders = true; }
            else if (line.compare(0, 5, "srcb=") == 0) { src.set_loc2(line.substr(5)); saw_srcb = saw_folders = true; }
            else if (line.compare(0, 4, "src=") == 0) { src.set_path(line.substr(4)); saw_folders = true; }
            else if (line.compare(0, 4, "exp=") == 0) { exp.set_path(line.substr(4)); saw_folders = true; }
            else if (line.compare(0, 5, "link=") == 0) link_samples = false;
            else if (line.compare(0, 6, "loops=") == 0) { cfg.scan.skip_loops = true; }
            else if (line.compare(0, 5, "wild=") == 0) wild = std::max(0, std::min(2, atoi(line.c_str() + 5)));
            else if (line.compare(0, 3, "px\t") == 0) {   /* px \t idx \t pitch \t decay \t choke \t start */
                int i, pi, de, ch, stt = 0;
                int n = sscanf(line.c_str() + 3, "%d\t%d\t%d\t%d\t%d", &i, &pi, &de, &ch, &stt);
                if (n >= 4 && i >= 0 && i < NPADS) {
                    pads[i].pitch = std::max(-12, std::min(12, pi));
                    pads[i].decay = std::max(0, std::min(100, de));
                    pads[i].choke = std::max(0, std::min(4, ch));
                    if (n >= 5) pads[i].start = std::max(0, std::min(100, stt));
                }
            }
            else if (line.compare(0, 5, "size=") == 0) { size_idx = 2; }
            else if (line.compare(0, 4, "pad\t") == 0) {
                /* pad \t idx \t locked \t pool \t cat \t gain \t path */
                std::vector<std::string> f;
                size_t a = 0;
                while (f.size() < 6) {
                    size_t t = line.find('\t', a);
                    if (t == std::string::npos) break;
                    f.push_back(line.substr(a, t - a));
                    a = t + 1;
                }
                if (f.size() < 6) continue;
                std::string path = line.substr(a);
                int i = atoi(f[1].c_str());
                if (i < 0 || i >= NPADS) continue;
                Pad &p = pads[i];
                p.locked = atoi(f[2].c_str()) != 0;
                p.pool = (uint32_t)strtoul(f[3].c_str(), 0, 10) & ((1u << NCAT) - 1);
                p.gain = (float)atof(f[5].c_str());
                if (!(p.gain >= 0 && p.gain <= 2)) p.gain = 1;
                p.has = !path.empty();
                p.sample.path = path;
                p.sample.cat = std::max(0, std::min(NCAT - 1, atoi(f[4].c_str())));
                drop_pad_locked(i);
            }
        }
        if (saw_folders) {
            if (!saw_srcb) src.set_loc2("");
            if (!saw_src2b) src2.set_loc2("");
            folders_changed = true;
        }
        sync_mirrors_locked();
        queue_loads_locked();
    }
};

/* "pad7_gain" -> pad 6, field "gain"; "sel_gain" -> the selected pad. false if not a pad key. */
bool split_key(Inst *in, const char *key, int *pad, const char **field) {
    if (!strncmp(key, "sel_", 4)) { *pad = in->sel; *field = key + 4; return true; }
    if (!strncmp(key, "pad", 3) && key[3] >= '0' && key[3] <= '9') {
        char *end;
        long n = strtol(key + 3, &end, 10);
        if (*end != '_' || n < 1 || n > NPADS) return false;
        *pad = (int)n - 1; *field = end + 1;
        return true;
    }
    return false;
}

void *e_create(const char *data_dir) {
    Inst *in = new Inst;
    in->quiet_until = now_ms() + QUIET_MS;
    in->plugin_dir = data_dir && *data_dir ? data_dir : "";
    in->data_dir = in->plugin_dir.empty() ? "/tmp/tb1200" : in->plugin_dir + "/data";
    make_dirs(in->data_dir);
    pt_theme_init(&in->theme, in->plugin_dir.empty() ? 0 : in->plugin_dir.c_str());
    if (!in->plugin_dir.empty()) {   /* <drive>/PotentialSuite Presets/PotentialKits, beside VST2 Plugins: updates keep it */
        std::string d = in->plugin_dir;
        for (int up = 0; up < 2 && !d.empty(); up++) { size_t sl = d.find_last_of('/'); d = sl == std::string::npos || sl == 0 ? std::string() : d.substr(0, sl); }
        if (!d.empty()) in->user_dir = d + "/TB-1200 Presets";
    }
    in->refresh_user();
    in->cfg = load_config(in->data_dir);
    in->def_roots = in->cfg.scan.roots;
    in->def_export = in->cfg.export_dir;
    if (!in->cfg.scan.roots.empty()) in->src.set_path(in->cfg.scan.roots[0]);
    if (in->cfg.scan.roots.size() > 1) in->src.set_loc2(in->cfg.scan.roots[1]);
    if (!in->cfg.scan.breaks.empty()) in->src2.set_path(in->cfg.scan.breaks);
    if (!in->cfg.scan.breaks2.empty()) in->src2.set_loc2(in->cfg.scan.breaks2);
    if (in->cfg.export_picked) in->exp.set_path(in->def_export);
    for (int i = 0; i < NSIZES; i++) if (SIZE_MB[i] * 1024LL * 1024 <= in->cfg.scan.max_bytes) in->size_idx = i;   /* conf's max_mb, rounded down to a choice */
    in->apply_folders_locked();
    in->sync_mirrors_locked();      /* the "<key>_on" mirrors must be right before any state is restored: a new track has none */
    in->sig = roots_signature(in->cfg.scan);
    in->cache_path = in->data_dir + "/index.cache";
    in->status = "Starting...";
    Shared &sh = shared();
    {
        std::lock_guard<std::mutex> l(sh.mu);
        if (sh.prefs_path.empty()) sh.prefs_path = in->data_dir + "/prefs.txt";
    }
    in->worker = std::thread([in] { in->worker_main(); });
    in->start_scan(false);       /* loads the cached index (or scans) and finds the folders the settings page offers */
    return in;
}

void e_destroy(void *h) {
    Inst *in = (Inst *)h;
    in->stop = true;
    in->jcv.notify_all();
    if (in->scanner.joinable()) in->scanner.join();
    if (in->worker.joinable()) in->worker.join();
    for (int i = 0; i < NPADS; i++) delete in->buf[i].exchange(0);
    in->reap(true);
    delete in;
}

void e_midi(void *h, const uint8_t *msg, int len) {
    Inst *in = (Inst *)h;
    if (len < 3 || (msg[0] & 0xF0) != 0x90 || msg[2] == 0) return;
    int n = msg[1], pad = -1;
    if (n < NPADS) pad = n;                      /* the drum-pad layout sends pad n as note n-1 */
    else if (n >= 36 && n < 36 + NPADS) pad = n - 36;
    if (pad >= 0) in->trigger(pad, msg[2]);
}

bool is_on(const char *v) { return atof(v) > 0.5; }

static int cat_id(const char *name);

void e_set_param(void *h, const char *key, const char *val) {
    Inst *in = (Inst *)h;
    if (pt_theme_set(&in->theme, key, val)) return;
    if (pm_set(&in->manual, key, val)) return;
    if (!strcmp(key, "state")) { in->set_state(val); return; }
    if (!strncmp(key, "tile_", 5)) { int i = atoi(key + 5) - 1; if (i >= 0 && i < NPADS) in->tile_tap(i); return; }
    if (!strncmp(key, "style_", 6)) { if (is_on(val)) in->apply_style(atoi(key + 6) - 1); return; }
    if (!strcmp(key, "dice")) { if (is_on(val)) in->roll(); return; }
    if (!strcmp(key, "wild")) { in->wild = std::max(0, std::min(2, (int)(atof(val) + 0.5))); return; }
    if (!strcmp(key, "user_save")) {
        bool on = is_on(val);
        if (on == in->user_armed.load()) return;
        if (!in->flip_ok(key)) { in->dirty |= D_SAVE; return; }   /* the touch's second flip: keep SAVE lit */
        in->user_armed = on;
        return;
    }
    if (!strcmp(key, "sel_type_prev") || !strcmp(key, "sel_type_next")) { if (is_on(val)) in->step_type(key[9] == 'n' ? 1 : -1); return; }
    if (!strncmp(key, "user_", 5)) { int n = atoi(key + 5) - 1; if (n >= 0 && n < NUSER) in->user_tap(n); return; }
    if (!strcmp(key, "generate")) { if (is_on(val)) in->generate(); return; }
    if (!strcmp(key, "clear_all")) { if (is_on(val)) in->clear_all(); return; }
    if (!strcmp(key, "unlock_all")) { if (is_on(val)) in->unlock_all(); return; }
    if (!strcmp(key, "normalise")) { if (is_on(val)) in->normalise(); return; }
    if (!strcmp(key, "export")) { if (is_on(val)) in->do_export_req(); return; }
    if (!strcmp(key, "rescan")) { if (is_on(val)) in->start_scan(true); return; }
    if (!strcmp(key, "all_breaks") || !strcmp(key, "run_stop")) {
        bool breaks = !strcmp(key, "all_breaks");
        bool on = is_on(val);
        bool cur = breaks ? in->all_breaks.load() : in->run_stop.load();
        if (on == cur) return;
        if (!in->flip_ok(key)) { in->dirty |= breaks ? D_BREAKS : D_RUN; return; }   /* the touch's second flip: keep the light on */
        if (breaks) { in->all_breaks = on; in->set_status(on ? "All breaks: NEW KIT" : "Drums: NEW KIT"); }
        else { in->run_stop = on; in->set_status(on ? "Stopped" : "Running"); }
        return;
    }
    {   /* SETTINGS: <src|exp>_<loc|sub>_<prev|next|prev10|next10> */
        static const char *const F[] = {"src_loc", "src_sub", "exp_loc", "exp_sub", "src2_loc", "src2_sub"};
        for (int w = 0; w < 6; w++) {
            size_t fl = strlen(F[w]);
            if (strncmp(key, F[w], fl) || key[fl] != '_') continue;
            const char *v = key + fl + 1;
            if (!is_on(val)) return;
            if (!strcmp(v, "prev")) in->step_folder(w, -1);
            else if (!strcmp(v, "next")) in->step_folder(w, 1);
            else if (!strcmp(v, "prev10")) in->step_folder(w, -10);
            else if (!strcmp(v, "next10")) in->step_folder(w, 10);
            return;
        }
    }
    if (!strncmp(key, "fl_pick:", 8)) { in->pick_folder(atoi(key + 8), atoi(val)); return; }
    if (!strcmp(key, "export_mode") || !strcmp(key, "skip_loops") || !strcmp(key, "max_size") || !strcmp(key, "prevent_dup") || !strcmp(key, "sp_colour")) return;
    if (!strcmp(key, "follow")) { in->follow = true; return; }
    if (!strcmp(key, "kit_pitch")) { in->kit_pitch = (int)lround(std::max(-12.0, std::min(12.0, atof(val)))); return; }
    if (!strcmp(key, "sp_speed")) { int m = (int)lround(atof(val)); if (m < 0) m = 0; if (m > 2) m = 2; in->sp_speed = m; return; }
    if (!strcmp(key, "sel_pad")) {
        std::lock_guard<std::mutex> l(in->mu);
        in->sel = std::max(0, std::min(NPADS - 1, (int)(atof(val) + 0.5) - 1));
        return;
    }
    int pad; const char *f;
    if (!split_key(in, key, &pad, &f)) return;
    if (!strcmp(f, "gain")) { std::lock_guard<std::mutex> l(in->mu); in->pads[pad].gain = (float)std::max(0.0, std::min(200.0, atof(val))) / 100.0f; }
    else if (!strcmp(f, "pitch")) { std::lock_guard<std::mutex> l(in->mu); in->pads[pad].pitch = (int)lround(std::max(-12.0, std::min(12.0, atof(val)))); }
    else if (!strcmp(f, "decay")) { std::lock_guard<std::mutex> l(in->mu); in->pads[pad].decay = (int)lround(std::max(0.0, std::min(100.0, atof(val)))); }
    else if (!strcmp(f, "attack")) { std::lock_guard<std::mutex> l(in->mu); in->pads[pad].start = (int)lround(std::max(0.0, std::min(100.0, atof(val)))); }
    else if (!strcmp(f, "choke")) { std::lock_guard<std::mutex> l(in->mu); in->pads[pad].choke = (int)lround(std::max(0.0, std::min(4.0, atof(val)))); }
    else if (!strcmp(f, "lock")) {
        std::lock_guard<std::mutex> l(in->mu);
        if (is_on(val) == in->pads[pad].locked || !in->flip_ok(key)) return;
        in->pads[pad].locked = is_on(val); in->sync_mirrors_locked();
        in->status = std::string("Pad ") + std::to_string(pad + 1) + (in->pads[pad].locked ? " locked" : " unlocked");
    }
    else if (!strncmp(f, "cat_", 4)) {      /* sel_cat_<name>: one category in/out of the pad's pool */
        int k = cat_id(f + 4);
        if (k >= 0) {
            std::lock_guard<std::mutex> l(in->mu);
            {   /* toggle one category in the pad's effective pool; ending up on the slot's default (or empty) means "default" again */
                uint32_t def = Inst::default_mask(pad), cur = in->pads[pad].pool ? in->pads[pad].pool : def;
                if (is_on(val) == (((cur >> k) & 1) != 0) || !in->flip_ok(key)) return;
                if (is_on(val)) cur |= 1u << k; else cur &= ~(1u << k);
                in->pads[pad].pool = (cur == def) ? 0 : cur;
            }
            in->sync_mirrors_locked();
        }
    }
    else if (!strcmp(f, "reroll")) { if (is_on(val)) in->reroll(pad); }
    else if (!strcmp(f, "clear")) { if (is_on(val)) in->clear_pad(pad); }
    else if (!strcmp(f, "play")) { if (is_on(val)) in->trigger(pad, 100); }
    else if (!strcmp(f, "fav")) { if (is_on(val)) in->favourite_reject(pad, false); }
    else if (!strcmp(f, "reject")) { if (is_on(val)) in->favourite_reject(pad, true); }
}

/* "melodic" is the old name of the instrument category. Saved projects still send that key. */
static int cat_id(const char *name) {
    if (!strcmp(name, "melodic")) return C_INSTRUMENT;
    for (int k = 0; k < NCAT; k++) if (!strcmp(name, CAT_NAME[k])) return k;
    return -1;
}
int put(char *buf, int n, const std::string &s) { snprintf(buf, n, "%s", s.c_str()); return (int)strlen(buf) + 1; }

int e_get_param(void *h, const char *key, char *buf, int n) {
    Inst *in = (Inst *)h;
    if (n <= 0) return 0;
    { int m = pt_theme_get(&in->theme, key, buf, n); if (m) return m; }
    { int m = pm_get(&in->manual, key, buf, n); if (m) return m; }
    size_t kl = strlen(key);
    if (!strncmp(key, "tile_", 5) && kl > 8 && !strcmp(key + kl - 3, "_on")) return put(buf, n, atoi(key + 5) - 1 == in->sel.load() ? "1" : "0");
    if (!strncmp(key, "user_", 5) && kl > 8 && !strcmp(key + kl - 3, "_on")) return put(buf, n, atoi(key + 5) - 1 == in->user_lit.load() ? "1" : "0");
    if (!strcmp(key, "user_save")) return put(buf, n, in->user_armed.load() ? "1" : "0");
    if (!strncmp(key, "user_", 5)) { int u = atoi(key + 5); if (u < 1 || u > NUSER) return 0; return put(buf, n, std::string(in->user_has[u - 1].load() ? "USER " : "EMPTY ") + std::to_string(u)); }
    if (!strcmp(key, "wild")) return put(buf, n, std::to_string(in->wild.load()));
    if (!strcmp(key, "dice") || !strncmp(key, "style_", 6)) return put(buf, n, "0");
    if (kl > 3 && !strcmp(key + kl - 3, "_on")) {     /* the wrapper polls these from the audio thread: lock-free, from the mirrors */
        std::string base(key, kl - 3);
        int pad; const char *f;
        if (!split_key(in, base.c_str(), &pad, &f)) return 0;
        if (!strcmp(f, "lock")) return put(buf, n, (in->lock_bits.load() >> pad) & 1 ? "1" : "0");
        if (!strncmp(f, "cat_", 4)) { int k = cat_id(f + 4); if (k >= 0) return put(buf, n, (in->pool_bits[pad].load() >> k) & 1 ? "1" : "0"); }
        return 0;
    }
    if (!strcmp(key, "state")) return put(buf, n, in->get_state());
    /* The wrapper polls every text param from the audio thread (to notice text that changed by itself): there a lock that is
     * busy (Generate holds them for a few ms) means "no text this time", never a wait. Other threads wait as usual. */
    bool audio = in->audio_known.load() && pthread_equal(pthread_self(), in->audio_tid);
    if (!strcmp(key, "banner")) {
        std::unique_lock<std::mutex> lb(in->mu, std::defer_lock);
        if (audio) { if (lb.try_lock() && in->banner_until && now_ms() < in->banner_until) return put(buf, n, in->banner_msg); }
        else { lb.lock(); if (in->banner_until && now_ms() < in->banner_until) return put(buf, n, in->banner_msg); }
    }
    if (!strcmp(key, "banner") || !strcmp(key, "lib_info")) {
        Shared &sh = shared();
        std::unique_lock<std::mutex> l(sh.mu, std::defer_lock);
        if (audio) { if (!l.try_lock()) return 0; } else l.lock();
        if (sh.scanning) return put(buf, n, "Scanning...");
        if (!in->folder_set.load()) return put(buf, n, "STANDBY");
        return put(buf, n, std::to_string(sh.lib->recs.size()) + " SAMPLES");
    }
    std::unique_lock<std::mutex> l(in->mu, std::defer_lock);
    if (audio) { if (!l.try_lock()) return 0; } else l.lock();
    if (!strncmp(key, "fl_count:", 9)) return put(buf, n, std::to_string(in->folder_count_locked(atoi(key + 9) & 3)));
    if (!strncmp(key, "fl_cur:", 7)) return put(buf, n, std::to_string(in->folder_cur_locked(atoi(key + 7) & 3)));
    if (!strncmp(key, "fl_item:", 8)) {
        const char *c2 = strchr(key + 8, ':');
        return c2 ? put(buf, n, in->folder_item_locked(atoi(key + 8) & 3, atoi(c2 + 1))) : 0;
    }
    if (!strcmp(key, "src_loc_name")) return put(buf, n, Inst::folder_label(in->src.locs[in->src.loc], "NOT SET", 44));
    if (!strcmp(key, "src2_loc_name")) return put(buf, n, Inst::folder_label(in->src2.locs[in->src2.loc], "NOT SET", 44));
    if (!strcmp(key, "exp_loc_name")) return put(buf, n, Inst::folder_label(in->exp.locs[in->exp.loc], "NOT SET", 44));
    if (!strcmp(key, "src_sub_name")) return put(buf, n, Inst::folder_label(in->src.loc2 > 0 && in->src.loc2 < (int)in->src.locs.size() ? in->src.locs[in->src.loc2] : std::string(), "NOT SET", 22));
    if (!strcmp(key, "src2_sub_name")) return put(buf, n, Inst::folder_label(in->src2.loc2 > 0 && in->src2.loc2 < (int)in->src2.locs.size() ? in->src2.locs[in->src2.loc2] : std::string(), "NOT SET", 22));
    if (!strcmp(key, "exp_sub_name")) return put(buf, n, Inst::sub_label(in->exp));
    if (!strncmp(key, "src_loc_", 8) || !strncmp(key, "src_sub_", 8) || !strncmp(key, "src2_loc_", 9) || !strncmp(key, "src2_sub_", 9) || !strncmp(key, "exp_loc_", 8) || !strncmp(key, "exp_sub_", 8)) return put(buf, n, "0");   /* triggers */
    if (!strcmp(key, "export_mode")) return put(buf, n, "0");
    if (!strcmp(key, "skip_loops")) return put(buf, n, "1");
    if (!strcmp(key, "max_size")) return put(buf, n, "2");
    if (!strcmp(key, "sp_colour")) return put(buf, n, "1");
    if (!strcmp(key, "sp_speed")) return put(buf, n, std::to_string(in->sp_speed.load()));
    if (!strcmp(key, "kit_pitch")) return put(buf, n, std::to_string(in->kit_pitch.load()));
    if (!strcmp(key, "status")) return put(buf, n, in->status);
    if (!strcmp(key, "export_name")) return put(buf, n, in->export_name.empty() ? "-" : in->export_name);
    if (!strcmp(key, "prevent_dup")) return put(buf, n, in->prevent_dup ? "1" : "0");
    if (!strcmp(key, "sel_pad")) return put(buf, n, std::to_string(in->sel.load() + 1));
    if (!strcmp(key, "follow")) return put(buf, n, "1");
    if (!strcmp(key, "all_breaks")) return put(buf, n, in->all_breaks.load() ? "1" : "0");
    if (!strcmp(key, "run_stop")) return put(buf, n, in->run_stop.load() ? "1" : "0");
    if (!strncmp(key, "tile_", 5)) return put(buf, n, "");
    int pad; const char *f;
    if (!split_key(in, key, &pad, &f)) return 0;
    const Pad &p = in->pads[pad];
    if (!strcmp(f, "pitch")) return put(buf, n, std::to_string(p.pitch));
    if (!strcmp(f, "decay")) return put(buf, n, std::to_string(p.decay));
    if (!strcmp(f, "attack")) return put(buf, n, std::to_string(p.start));
    if (!strcmp(f, "choke")) return put(buf, n, std::to_string(p.choke));
    if (!strcmp(f, "name") || !strcmp(f, "name_full")) {
        if (!p.has) return put(buf, n, "(empty)");
        std::string s = short_name(p.sample.path, 23);
        if (in->loaded[pad] == 2) s = "! " + short_name(p.sample.path, 21);
        return put(buf, n, s);
    }
    if (!strncmp(f, "cat_", 4)) {            /* a text param (its look is baked into the skin): the label; the state is "<key>_on" */
        int k = cat_id(f + 4);
        if (k >= 0) return put(buf, n, CAT_SHORT[k]);
        return 0;
    }
    if (!strcmp(f, "cat")) return put(buf, n, p.has ? CAT_NAME[p.sample.cat] : "-");
    if (!strcmp(f, "pill")) {
        std::string s = p.has ? CAT_SHORT[p.sample.cat] : "-";
        if (p.pool) {       /* an override: the first chosen category, "+" when several */
            int first = 0, cnt = 0;
            for (int k = NCAT - 1; k >= 0; k--) if ((p.pool >> k) & 1) { first = k; cnt++; }
            s = std::string(CAT_SHORT[first]) + (cnt > 1 ? "+" : "");
        }
        return put(buf, n, s);
    }
    if (!strcmp(f, "type")) return put(buf, n, Inst::type_label(p, pad));
    if (!strcmp(f, "type_prev") || !strcmp(f, "type_next")) return put(buf, n, "0");
    if (!strcmp(f, "gain")) return put(buf, n, std::to_string((int)(p.gain * 100.0f + 0.5f)));
    if (!strcmp(f, "lock")) return put(buf, n, "LOCK");
        if (!strcmp(f, "reroll") || !strcmp(f, "play") || !strcmp(f, "clear") || !strcmp(f, "fav") || !strcmp(f, "reject")) return put(buf, n, "0");
    return 0;
}

void e_render(void *h, int16_t *out, int frames) {
    Inst *in = (Inst *)h;
    if (!in->audio_known.load()) { in->audio_tid = pthread_self(); in->audio_known = true; }
    if (in->run_stop.load()) {
        for (int p = 0; p < NPADS; p++) { in->pending[p].exchange(0); in->voice[p].p = 0; }
        memset(out, 0, (size_t)frames * 2 * sizeof(int16_t));
        return;
    }
    static const float CUT_K = 0.985f;
    int speed = in->sp_speed.load();
    int kitp = in->kit_pitch.load();
    for (int p = 0; p < NPADS; p++) {
        int v = in->pending[p].exchange(0);
        if (!v) continue;
        const Pcm *pcm = in->buf[p].load();
        if (!pcm) continue;
        const Pad &pd = in->pads[p];
        Inst::Voice &vo = in->voice[p];
        uint32_t total = pcm->frames();
        int semi = pd.pitch + kitp;
        if (semi > 24) semi = 24;
        if (semi < -24) semi = -24;
        vo.p = pcm;
        vo.pos = start_at(total, pd.start);
        vo.end = end_at(total, pd.decay);
        if (vo.end < vo.pos + 2) vo.end = vo.pos + 2;
        vo.amp = (v / 127.0f) * shaped_gain(pd.gain);
        vo.rate = pow(2.0, semi / 12.0);
        if (vo.rate < 0.25) vo.rate = 0.25;
        vo.fade = 1; vo.cut = 1;
        vo.colour.reset();
        vo.colour.set_speed(speed);
        if (pd.choke > 0)
            for (int q = 0; q < NPADS; q++)
                if (q != p && in->pads[q].choke == pd.choke && in->voice[q].p) in->voice[q].cut = CUT_K;
    }
    float mix[256 * 2];
    int n = frames > 256 ? 256 : frames;
    memset(mix, 0, sizeof(float) * n * 2);
    for (int p = 0; p < NPADS; p++) {
        Inst::Voice &vo = in->voice[p];
        if (!vo.p) continue;
        uint32_t total = vo.p->frames();
        const int16_t *sm = &vo.p->lr[0];
        for (int k = 0; k < n; k++) {
            if (vo.pos >= vo.end || vo.pos >= total) { vo.p = 0; break; }
            uint32_t i0 = (uint32_t)vo.pos;
            float e = end_env(i0, (uint32_t)vo.end) * vo.amp * vo.fade;
            float l = sm[i0 * 2] * e, r = sm[i0 * 2 + 1] * e;
            vo.colour.process(l, r);
            mix[k * 2] += l; mix[k * 2 + 1] += r;
            vo.pos += vo.rate;
            vo.fade *= vo.cut;
        }
    }
    for (int i = 0; i < n * 2; i++) out[i] = clamp16(mix[i]);
    for (int i = n * 2; i < frames * 2; i++) out[i] = 0;
}

const mpc_engine_t ENGINE = {e_create, e_destroy, e_midi, e_set_param, e_get_param, e_render, 0, 0};

}  // namespace

extern "C" const mpc_engine_t *mpc_engine(void) { return &ENGINE; }

/* Values the engine changed by itself (the selection following the pad played, a style, ROLL, a USER kit, MATCH LEVELS,
 * SAVE going out after a save): one key per call, so MPC's controls follow. Runs on the audio thread: atomics only. */
extern "C" int mpc_engine_changed(void *h, char *key, int len) {
    Inst *in = (Inst *)h;
    int s = in->sel.load();
    if (s != in->reported_sel) { in->reported_sel = s; in->dirty |= D_SEL; }
    uint32_t d = in->dirty.load();
    if (!d) return 0;
    int i = __builtin_ctz(d);
    in->dirty &= ~(1u << i);
    snprintf(key, len, "%s", DIRTY_KEY[i]);
    return 1;
}
