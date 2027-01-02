/* Lucky Dip core test (x86): classifier, scanner, assignment, loudness, WAV decode, XPM export.
 *   g++ -std=gnu++11 -fsanitize=address,undefined -Isrc tests/core_test.cpp -o /tmp/core_test && /tmp/core_test */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "ld_audio.h"
#include "ld_core.h"
#include "ld_xpm.h"
using namespace ld;
static int fails;
#define CHECK(c, ...) do { printf("%s ", (c) ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!(c)) fails++; } while (0)

static void put_le(std::string &s, uint32_t v, int n) { for (int i = 0; i < n; i++) s += (char)((v >> (8 * i)) & 255); }
static std::string make_wav(int ch, int bits, int rate, int frames, bool extensible = false) {
    std::string d;
    for (int i = 0; i < frames; i++)
        for (int c = 0; c < ch; c++) {
            int v = (int)(8000.0 * ((i % 40) < 20 ? 1 : -1));     /* square wave, a known RMS */
            if (bits == 16) put_le(d, (uint16_t)v, 2); else if (bits == 24) put_le(d, (uint32_t)(v * 256) & 0xFFFFFF, 3); else put_le(d, 128 + v / 256, 1);
        }
    std::string f = "RIFF"; put_le(f, 4 + 8 + (extensible ? 40 : 16) + 8 + d.size(), 4); f += "WAVE";
    f += "fmt "; put_le(f, extensible ? 40 : 16, 4); put_le(f, extensible ? 0xFFFE : 1, 2); put_le(f, ch, 2); put_le(f, rate, 4);
    put_le(f, rate * ch * bits / 8, 4); put_le(f, ch * bits / 8, 2); put_le(f, bits, 2);
    if (extensible) { put_le(f, 22, 2); put_le(f, bits, 2); put_le(f, 3, 4); put_le(f, 1, 2); f += std::string("\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71", 14); }
    f += "data"; put_le(f, d.size(), 4); f += d;
    return f;
}
static void wr(const std::string &path, const std::string &data) { make_dirs(path.substr(0, path.find_last_of('/'))); write_text(path, data); }

int main() {
    Classifier cl;
    std::vector<std::string> v;
    /* the examples from sample_classifier.mjs's own doc comments */
    v = {"Percussion", "Closed Hat"};  CHECK(cl.classify(v, "") == C_CLOSED_HAT, "deepest folder wins: closed hat");
    v = {"One Shots"};                 CHECK(cl.classify(v, "punchy_kick_01.wav") == C_KICK, "filename fallback: kick");
    CHECK(cl.classify_filename("KD_04.wav") == C_KICK && cl.classify({"KD"}, "hit.wav") == C_KICK, "kd is a kick");
    v = {"Kicks"};                     CHECK(cl.classify(v, "snare_layer.wav") == C_KICK, "folder beats filename");
    v = {"Textures"};                  CHECK(cl.classify(v, "") == C_INSTRUMENT, "textures -> instrument");
    CHECK(cl.classify_filename("chord_01.wav") == C_INSTRUMENT && cl.classify_filename("lead.wav") == C_INSTRUMENT
          && cl.classify({"Synth"}, "x.wav") == C_INSTRUMENT && cl.classify_filename("guitar_01.wav") == C_INSTRUMENT
          && cl.classify({"Keys"}, "rhodes.wav") == C_INSTRUMENT, "synth, chord, lead, guitar and keys are instruments");
    CHECK(cl.classify_filename("stab_01.wav") == C_STAB && cl.classify({"Stabs"}, "hit.wav") == C_STAB, "stabs are their own type");
    CHECK(cl.classify_filename("tom_02.wav") == C_TOM && cl.classify({"Floor"}, "ft.wav") == C_TOM, "toms, including a floor folder");
    CHECK(cl.classify_filename("cowbell.wav") == C_BELL && cl.classify_filename("cb_01.wav") == C_BELL && cl.classify({"Cowbells"}, "x.wav") == C_BELL, "cowbell and cb are bells");
    CHECK(cl.classify_filename("sfx_hit.wav") == C_FX && cl.classify({"FX"}, "hit.wav") == C_FX, "fx and sfx are fx");
    CHECK(cl.classify_filename("glitch_04.wav") == C_OTHER && cl.classify({"Vox"}, "ah.wav") == C_OTHER, "glitch and vox stay other");
    CHECK(cl.classify({"Breaks"}, "amen.wav") == C_OTHER, "a folder named Breaks is not a break by itself");
    v = {"Misc"};                      CHECK(cl.classify(v, "xyzzy.wav") == C_OTHER, "unmatched -> other");
    v = {"Hi-Hats"};                   CHECK(cl.classify(v, "Hihat Closed 01.wav") == C_CLOSED_HAT, "hat folder promoted by filename");
    v = {"Bass"};                      CHECK(cl.classify(v, "") == C_BASS && cl.classify_filename("bassline.wav") == C_OTHER, "bassline is not bass (token-exact)");
    {
        std::vector<int> all = pool_cats(0, 1u << C_OTHER);
        bool bad = false;
        for (size_t i = 0; i < all.size(); i++) if (all[i] == C_BREAKS || all[i] == C_INSTRUMENT) bad = true;
        CHECK(!bad && (int)all.size() == NCAT - 2, "OTHER omits breaks and instruments (%d)", (int)all.size());
        std::vector<int> grid = pool_cats(13, 0);
        bad = false;
        for (size_t i = 0; i < grid.size(); i++) if (grid[i] == C_BREAKS || grid[i] == C_INSTRUMENT) bad = true;
        CHECK(!bad && (int)grid.size() == NCAT - 2, "an OTHER pad on the grid does the same (%d)", (int)grid.size());
        std::vector<int> kick = pool_cats(0, 1u << C_KICK);
        CHECK(kick.size() == 1 && kick[0] == C_KICK, "a kick type stays a kick");
    }
    CHECK(cl.classify_filename("DeepKick_01.wav") == C_KICK, "camelCase split");
    CHECK(cl.classify_filename("open hat 909.wav") == C_OPEN_HAT, "longest window: open hat beats hat");
    CHECK(cl.classify_filename("808.wav") == C_BASS && cl.classify_filename("deep_sub_02.wav") == C_BASS, "808 and sub are bass");
    CHECK(cl.classify_filename("808_kick_01.wav") == C_KICK && cl.classify_filename("808_snare.wav") == C_SNARE, "a named 808 drum stays that drum");
    CHECK(cl.classify({"808"}, "note.wav") == C_BASS, "an 808 folder is bass");
    CHECK(cl.lookup("shaker") == C_HAT, "shaker is hat (first writer wins)");
    CHECK(looks_like_loop("PercLp 11.wav") && looks_like_loop("Perc Lp 02.wav") && looks_like_loop("perc_LP_03.wav") && !looks_like_loop("Help me.wav") && !looks_like_loop("Clip.wav") && looks_like_loop_dir("Clips & Loops") && !looks_like_loop_dir("Kicks"), "Lp is a loop word, Help/Clip are not; loop folders");
    CHECK(looks_like_loop("Drum Loop 90.wav") && looks_like_loop("x [120].wav") && looks_like_loop("a 128 bpm.wav") && !looks_like_loop("Kick 01.wav"), "loop heuristic");

    /* matchGains: attenuate-only toward the 25th percentile */
    float rms[NPADS] = {0}, g[NPADS];
    rms[0] = 0.4f; rms[1] = 0.2f; rms[2] = 0.1f; rms[3] = 0.05f;
    match_gains(rms, g);
    CHECK(g[3] == 1.0f, "quietest keeps unity");
    CHECK(g[4] == 1.0f && g[0] >= 0.15f && g[0] < g[1] && g[1] < g[2], "louder pads are turned down, nothing boosted (%.3f %.3f %.3f)", g[0], g[1], g[2]);

    /* a scratch library */
    char tmpl[] = "/tmp/ldtestXXXXXX";
    std::string root = mkdtemp(tmpl);
    std::string wav = make_wav(1, 16, 44100, 4410);
    const char *files[] = {"Kicks/k1.wav", "Kicks/k2.wav", "Snares/s1.wav", "Snares/s2.wav", "Hats/Closed Hats/c1.wav", "LuckyDip-0101-000000/k1.wav", "Misc/Loop 120 bpm.wav", "Clips & Loops/c1.wav", "Hats/PercLp 11.wav", "Hats/Perc Lp 02.wav", "Hats/Help me.wav", "Hats/Clip.wav", "Fx/f1.wav", "Synth/pad1.wav", "Claps/cl1.wav", ".hidden/x.wav", "Kicks/notes.txt"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) wr(root + "/" + files[i], wav);
    ScanOpts so; so.roots.push_back(root);
    Library lib; ScanStats st;
    scan_library(so, cl, lib.recs, st);
    lib.rebuild();
    CHECK(lib.recs.size() == 10, "scan found %zu samples (want 10: no loops, loop folders, hidden or non-audio)", lib.recs.size());
    CHECK(st.loops == 4, "loops skipped: %zu (Loop 120 bpm, PercLp 11, Perc Lp 02, the Clips & Loops folder)", st.loops);
    CHECK(lib.by_cat[C_KICK].size() == 2 && lib.by_cat[C_CLOSED_HAT].size() == 1, "classified by folder");
    wr(root + "/BrkA/a.wav", std::string(1100 * 1024, 'x'));
    wr(root + "/BrkB/b.wav", std::string(1100 * 1024, 'y'));
    wr(root + "/BrkB/tiny.wav", wav);
    ScanOpts sb; sb.breaks = root + "/BrkA"; sb.breaks2 = root + "/BrkB";
    Library bl; ScanStats bst;
    scan_library(sb, cl, bl.recs, bst);
    bl.rebuild();
    CHECK(bl.by_cat[C_BREAKS].size() == 2, "both breaks folders are used, short files are not: %zu", bl.by_cat[C_BREAKS].size());
    wr(root + "/Kicks/two.wav", std::string(2 * 1024 * 1024, 'z'));
    wr(root + "/Kicks/over.wav", std::string(2 * 1024 * 1024 + 1, 'q'));
    wr(root + "/Toms/t.wav", wav);
    wr(root + "/Bells/cowbell.wav", wav);
    Library drums; ScanStats dst;
    scan_library(so, cl, drums.recs, dst);
    drums.rebuild();
    int kept_two = 0, kept_over = 0;
    for (size_t i = 0; i < drums.recs.size(); i++) {
        if (drums.recs[i].path.find("/two.wav") != std::string::npos) kept_two++;
        if (drums.recs[i].path.find("/over.wav") != std::string::npos) kept_over++;
    }
    CHECK(kept_two == 1 && kept_over == 0, "every drum type keeps a 2 MB file and drops the next byte (%d, %d)", kept_two, kept_over);
    CHECK(drums.by_cat[C_TOM].size() == 1 && drums.by_cat[C_BELL].size() == 1, "tom and bell folders classify");
    {
        Library ol;
        Rec rk; rk.path = "/k"; rk.cat = C_KICK; ol.recs.push_back(rk);
        Rec ri; ri.path = "/i"; ri.cat = C_INSTRUMENT; ol.recs.push_back(ri);
        Rec rb; rb.path = "/b"; rb.cat = C_BREAKS; ol.recs.push_back(rb);
        Rec rt; rt.path = "/t"; rt.cat = C_TOM; ol.recs.push_back(rt);
        ol.rebuild();
        bool bad = false;
        for (int s = 1; s < 30; s++) {
            Pad q[NPADS]; q[0].pool = 1u << C_OTHER;
            assign_kit(q, ol, (uint32_t)s);
            if (!q[0].has || q[0].sample.cat == C_INSTRUMENT || q[0].sample.cat == C_BREAKS) bad = true;
        }
        CHECK(!bad, "selecting OTHER never draws a break or an instrument");
    }

    Pad pads[NPADS];
    AssignResult r = assign_kit(pads, lib, 1234);
    CHECK(pads[0].has && pads[0].sample.cat == C_KICK, "pad 1 is a kick");
    CHECK(pads[1].has && pads[1].sample.cat == C_SNARE, "pad 2 is a snare");
    std::set<std::string> uniq;
    for (int i = 0; i < NPADS; i++) if (pads[i].has) uniq.insert(pads[i].sample.path);
    int filled = 0; std::string empty;
    for (int i = 0; i < NPADS; i++) { filled += pads[i].has; if (!pads[i].has) empty += " " + std::to_string(i + 1); }
    /* this library has no open hat, ride, percussion, crash or bass: those pads fall back to a close sound */
    CHECK(r.unresolved == 0 && filled == 16, "%d pads filled, empty:%s (missing types fall back)", filled, empty.c_str());
    CHECK(pads[5].has && (pads[5].sample.cat == C_HAT || pads[5].sample.cat == C_CLOSED_HAT || pads[5].sample.cat == C_OPEN_HAT),
          "open-hat pad falls back to a hat (cat %d)", pads[5].has ? pads[5].sample.cat : -1);
    CHECK(pads[14].has && (pads[14].sample.cat == C_KICK || pads[14].sample.cat == C_BASS),
          "bass pad falls back to a kick (cat %d)", pads[14].has ? pads[14].sample.cat : -1);
    Pad again[NPADS];
    assign_kit(again, lib, 1234);
    bool same = true;
    for (int i = 0; i < NPADS; i++) same = same && again[i].sample.path == pads[i].sample.path;
    CHECK(same, "same seed, same kit");
    pads[0].locked = true;
    std::string keep = pads[0].sample.path;
    assign_kit(pads, lib, 99);
    CHECK(pads[0].sample.path == keep, "a locked pad survives Generate");
    lib.rejects.insert(lib.recs[lib.by_cat[C_KICK][0]].path);
    for (int s = 1; s < 20; s++) { Pad q[NPADS]; assign_kit(q, lib, s); CHECK(q[0].sample.path != lib.recs[lib.by_cat[C_KICK][0]].path, "seed %d: rejected sample never picked", s); if (fails) break; }

    /* WAV decode */
    Pcm pcm;
    CHECK(decode(root + "/Kicks/k1.wav", pcm) && pcm.frames() == 4410 && pcm.src_frames == 4410, "decode 16-bit mono 44.1k: %u frames", pcm.frames());
    CHECK(fabsf(pcm.rms - 8000.0f / 32768.0f) < 0.01f, "rms %.4f", pcm.rms);
    wr(root + "/w/a.wav", make_wav(2, 24, 48000, 4800));
    CHECK(decode(root + "/w/a.wav", pcm) && pcm.frames() == 4410 && pcm.src_frames == 4800, "decode 24-bit stereo 48k resampled to %u frames", pcm.frames());
    wr(root + "/w/b.wav", make_wav(2, 16, 44100, 1000, true));
    CHECK(decode(root + "/w/b.wav", pcm) && pcm.frames() == 1000, "decode WAVE_FORMAT_EXTENSIBLE");
    CHECK(!decode(root + "/w/none.wav", pcm), "missing file fails cleanly");
    wr(root + "/w/junk.wav", "RIFFxxxxWAVEjunk");
    CHECK(!decode(root + "/w/junk.wav", pcm), "junk file fails cleanly");
    CHECK(frame_count(root + "/Kicks/k1.wav") == 4410, "frame_count for SliceEnd");

    /* XPM export */
    pads[0].locked = false;
    ExportResult xr = export_xpm(root + "/out", "Test Kit", pads);
    CHECK(xr.ok && xr.pads == 16 && xr.gathered > 0, "export ok: %d pads, %d gathered", xr.pads, xr.gathered);
    std::vector<uint8_t> xb; read_file(xr.path, xb);
    std::string x(xb.begin(), xb.end());
    CHECK(x.find("<ProgramName>Test Kit</ProgramName>") != std::string::npos, "program name");
    CHECK(x.find("<Instrument number=\"128\">") != std::string::npos && x.find("<Instrument number=\"129\">") == std::string::npos, "128 instruments");
    CHECK(x.find("<SliceEnd>33688</SliceEnd>") == std::string::npos && x.find("<SliceEnd>4410</SliceEnd>") != std::string::npos, "SliceEnd is the real frame count");
    CHECK(x.find("\r\n") != std::string::npos, "CRLF line endings");
    CHECK(x.find("&quot;Type&quot;: {\r\n") == std::string::npos && x.find("&quot;Type&quot;: {\n            &quot;value0&quot;: 2") != std::string::npos, "program Type untouched by pad colours");
    CHECK(x.find("&quot;value0&quot;: 8323072") != std::string::npos, "pad 1 (kick) coloured 7f0000");
    std::vector<uint8_t> man; CHECK(!read_file(root + "/out/Test Kit/MANIFEST.txt", man), "export does not write MANIFEST.txt");
    CHECK(x.find("<SampleName>KICK 1</SampleName>") != std::string::npos && x.find("<SampleName>SNARE 1</SampleName>") != std::string::npos, "copied kit names samples by type");
    CHECK(read_file(root + "/out/Test Kit/KICK 1.wav", xb), "generic wav written");
    CHECK(generic_sample_name(C_BREAKS, 1) == "BREAK 01" && generic_sample_name(C_BREAKS, 12) == "BREAK 12", "break files are BREAK 01, BREAK 02");
    ExportResult xl = export_xpm(root + "/out2", "Linked", pads, true);
    std::vector<uint8_t> xlb; read_file(xl.path, xlb);
    std::string linked(xlb.begin(), xlb.end());
    CHECK(xl.ok && linked.find("<SampleName>k1</SampleName>") != std::string::npos && linked.find("<SampleName>KICK 1</SampleName>") == std::string::npos, "a linked kit keeps the original names");

    printf(fails ? "FAILED (%d)\n" : "PASSED\n", fails);
    std::string cmd = "rm -rf " + root; if (system(cmd.c_str())) {}
    return fails ? 1 : 0;
}
