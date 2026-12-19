// Host security test for signed LoRa frames (cc_secure). Not part of the firmware build.
// From the project folder:
//   g++ -std=c++17 -O2 -Wall -Wextra -I components/proto/include test_secure.cpp components/proto/cc_secure.cpp -o ts && ./ts
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#include "cc_secure.h"

static int s_fail = 0, s_checks = 0;
#define CHECK(cond) do { s_checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); s_fail++; } } while (0)

static CareConnectPacket sample()
{
    CareConnectPacket p{};
    p.version = 1; p.type = 1; p.source_id = 0x2005; p.dest_id = 0x0100;
    p.msg_no = 77; p.hops_flags = 0; p.alert_kind = 1; p.battery_mv = 4310; p.reserved_rssi = 0;
    return p;
}

int main(int argc, char **argv)
{
    uint8_t key[CC_KEY_LEN];
    for (int i = 0; i < 16; ++i) key[i] = static_cast<uint8_t>(i);
    uint8_t msg[64];
    for (int i = 0; i < 64; ++i) msg[i] = static_cast<uint8_t>(i);

    // S1: SipHash-2-4 reference values (key 00..0f, message 00..n-1)
    CHECK(cc_siphash24(key, msg, 0) == 0x726fdb47dd0e0e31ULL);   // empty message
    CHECK(cc_siphash24(key, msg, 15) == 0xa129ca6149be45e5ULL);  // vector from the SipHash paper
    if (argc > 1 && strcmp(argv[1], "--dump") == 0) {            // for cross-checking with a second implementation
        for (int n = 0; n < 64; ++n) printf("%d %016llx\n", n, (unsigned long long)cc_siphash24(key, msg, n));
        return 0;
    }

    uint8_t nk[CC_KEY_LEN];
    CHECK(cc_parse_key("000102030405060708090a0b0c0d0e0f", nk) && memcmp(nk, key, 16) == 0);
    CHECK(!cc_parse_key("000102030405060708090a0b0c0d0e0", nk));     // 31 chars
    CHECK(!cc_parse_key("000102030405060708090a0b0c0d0e0g", nk));    // not hex
    CHECK(!cc_parse_key(nullptr, nk));

    // S2: seal and open round trip
    const CareConnectPacket p = sample();
    uint8_t f[CC_FRAME_LEN];
    CHECK(cc_frame_seal(p, 0xF201, 0x00230001, key, f) == 24);
    CareConnectPacket q{}; uint16_t snd = 0; uint32_t ctr = 0;
    CHECK(cc_frame_open(f, 24, key, &q, &snd, &ctr) == CcOpen::OK);
    CHECK(memcmp(&p, &q, sizeof(p)) == 0 && snd == 0xF201 && ctr == 0x00230001);

    // S3: every single-bit change anywhere in the 24 bytes is rejected (192 cases)
    int tamper_ok = 0;
    for (int bit = 0; bit < 24 * 8; ++bit) {
        uint8_t g[24]; memcpy(g, f, 24);
        g[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
        if (cc_frame_open(g, 24, key, &q, &snd, &ctr) == CcOpen::BAD_MIC) tamper_ok++;
    }
    CHECK(tamper_ok == 192);
    printf("S3 tamper: %d of 192 single-bit changes rejected\n", tamper_ok);

    // S4: frames sealed with any other key are rejected (10,000 random keys)
    std::mt19937_64 rng(20261110);
    int wrongkey_rej = 0;
    for (int i = 0; i < 10000; ++i) {
        uint8_t k2[16];
        for (auto &b : k2) b = static_cast<uint8_t>(rng());
        uint8_t g[24];
        cc_frame_seal(p, 0xF201, 5, k2, g);
        if (cc_frame_open(g, 24, key, &q, &snd, &ctr) == CcOpen::BAD_MIC) wrongkey_rej++;
    }
    CHECK(wrongkey_rej == 10000);
    printf("S4 wrong key: %d of 10000 rejected\n", wrongkey_rej);

    // S5: a forger without the key guessing the 4-byte code (2,000,000 random guesses)
    long accepted = 0;
    for (long i = 0; i < 2000000; ++i) {
        uint8_t g[24]; memcpy(g, f, 24);
        g[9] = 1;                                    // change the call to an emergency...
        g[8] = static_cast<uint8_t>(i & 0x0F);       // ...and vary other fields
        uint32_t guess = static_cast<uint32_t>(rng());
        memcpy(g + 20, &guess, 4);
        if (cc_frame_open(g, 24, key, &q, &snd, &ctr) == CcOpen::OK) accepted++;
    }
    CHECK(accepted <= 2);                            // expected 2,000,000 / 2^32 = 0.0005
    printf("S5 forged code: %ld of 2000000 random guesses accepted (expected about 0.0005)\n", accepted);

    // S6: wrong lengths, including old unsigned 14-byte frames
    int len_ok = 0, len_cases = 0;
    for (size_t n = 0; n <= 40; ++n) {
        if (n == 24) continue;
        len_cases++;
        uint8_t g[40] = {};
        memcpy(g, f, n < 24 ? n : 24);
        if (cc_frame_open(g, n, key, &q, &snd, &ctr) == CcOpen::BAD_LENGTH) len_ok++;
    }
    CHECK(len_ok == len_cases);
    printf("S6 length: %d of %d wrong lengths rejected (0-40 bytes)\n", len_ok, len_cases);

    // S7: replay guard
    ReplayGuard g;
    CHECK(g.accept(0xF201, 100, 0));          // first frame
    CHECK(!g.accept(0xF201, 100, 10));        // same frame played back
    CHECK(!g.accept(0xF201, 99, 20));         // older frame played back
    CHECK(g.accept(0xF201, 101, 30));         // next frame
    CHECK(g.accept(0x2005, 5, 40));           // other senders are independent
    CHECK(!g.accept(0x2005, 5, 50));
    CHECK(g.accept(0xF201, (2u << 16) | 1, 60));   // sender restarted: higher epoch accepted
    CHECK(!g.accept(0xF201, 101, 70));        // its old frames now rejected

    // S8: capacity: 96 senders remembered; a 97th makes it forget the least recently heard
    ReplayGuard h;
    for (uint16_t s = 1; s <= 96; ++s) CHECK(h.accept(s, 10, s));
    int remembered = 0;
    for (uint16_t s = 1; s <= 96; ++s) if (!h.accept(s, 10, 1000 + s)) remembered++;
    CHECK(remembered == 96);
    CHECK(h.accept(500, 10, 2000));           // 97th sender
    CHECK(h.accept(1, 10, 2001));             // sender 1 (least recently heard) was forgotten: replay accepted once
    printf("S8 capacity: %d of 96 senders remembered; the 97th evicts the least recently heard\n", remembered);

    // S9: receiver restart forgets counters (documented limit: one old frame per sender accepted once)
    h.reset();
    CHECK(h.accept(2, 10, 3000));
    CHECK(!h.accept(2, 10, 3001));

    // S10: 38-byte LABEL frames (Update 11): round trip, tamper, wrong key, length confusion
    {
        CareConnectPacket lp = sample();
        lp.type = CC_TYPE_LABEL; lp.alert_kind = 5; lp.battery_mv = 7;
        CcLabel lab{};
        cc_label_make(&lab, CC_ICON_WATER, CC_LABEL_ENABLED, "WATER");
        uint8_t e[CC_FRAME_EXT_LEN];
        CHECK(cc_frame_seal_ext(lp, reinterpret_cast<const uint8_t *>(&lab), 0x0100, 0x00230002, key, e) == 38);
        CareConnectPacket lq{}; CcLabel got{}; bool has = false;
        CHECK(cc_frame_open_any(e, 38, key, &lq, reinterpret_cast<uint8_t *>(&got), &has, &snd, &ctr) == CcOpen::OK);
        CHECK(has && memcmp(&lp, &lq, sizeof(lp)) == 0 && memcmp(&lab, &got, sizeof(lab)) == 0 &&
              snd == 0x0100 && ctr == 0x00230002);
        // a normal 24-byte frame still opens through the same call, without extension
        CHECK(cc_frame_open_any(f, 24, key, &lq, reinterpret_cast<uint8_t *>(&got), &has, &snd, &ctr) == CcOpen::OK && !has);
        int ext_tamper = 0;
        for (int bit = 0; bit < 38 * 8; ++bit) {
            uint8_t g[38]; memcpy(g, e, 38);
            g[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
            if (cc_frame_open_any(g, 38, key, &lq, nullptr, &has, &snd, &ctr) == CcOpen::BAD_MIC) ext_tamper++;
        }
        CHECK(ext_tamper == 304);
        printf("S10 label frames: %d of 304 single-bit changes rejected\n", ext_tamper);
        uint8_t k2[16]; memcpy(k2, key, 16); k2[15] ^= 1;
        CHECK(cc_frame_open_any(e, 38, k2, &lq, nullptr, &has, &snd, &ctr) == CcOpen::BAD_MIC);
        int len_bad = 0, n_cases = 0;
        for (size_t n = 0; n <= 48; ++n) {
            if (n == 24 || n == 38) continue;
            n_cases++;
            uint8_t g[48] = {};
            memcpy(g, e, 38);
            if (cc_frame_open_any(g, n, key, &lq, nullptr, &has, &snd, &ctr) == CcOpen::BAD_LENGTH) len_bad++;
        }
        CHECK(len_bad == n_cases);
        // the first 24 bytes of a label frame are not a valid normal frame (no splicing)
        CHECK(cc_frame_open_any(e, 24, key, &lq, nullptr, &has, &snd, &ctr) == CcOpen::BAD_MIC);
        // label helpers
        CcLabelSet set; cc_label_defaults(&set);
        char nm[CC_LABEL_TEXT_LEN + 1];
        CHECK(strcmp(cc_label_text(set.keys[0], 1, nm), "EMERGENCY") == 0 && (set.keys[0].flags & CC_LABEL_URGENT));
        CHECK(!(set.keys[4].flags & CC_LABEL_ENABLED) && strcmp(cc_label_text(set.keys[4], 5, nm), "KEY 5") == 0);
        CcLabel full{}; cc_label_make(&full, 0, 0, "ABCDEFGHIJKLMNOP");      // longer than 12: cut
        CHECK(strcmp(cc_label_text(full, 2, nm), "ABCDEFGHIJKL") == 0);
        CcLabel odd{}; cc_label_make(&odd, 0, 0, "W\xC3\xA4TER");          // non-ASCII shown as '?'
        CHECK(strcmp(cc_label_text(odd, 2, nm), "W??TER") == 0);
        CcLabel empty{}; cc_label_make(&empty, 0, 0, "");
        CHECK(strcmp(cc_label_text(empty, 6, nm), "KEY 6") == 0);
    }

    printf("%s: %d checks, %d failed\n", s_fail ? "FAILED" : "ALL PASSED", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
