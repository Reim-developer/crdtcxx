// Corpus replay: run every seed file through the library.
//
// Usage: crdtcxx_corpus_replay <mode> <file> ...
//   mode is decode, snapshot, or session, selecting the
//   invariants in check_input.hxx, check_snapshot.hxx, or
//   check_session.hxx — the same checks the libFuzzer
//   harnesses run.
//
// Seeds are lowercase hex text, one line per file (hex text, not raw
// bytes, because the push route reads every snapshot file as UTF-8).
// Each file is hex-decoded, then run through the invariants in
// check_input.hxx. Any violation fails the run. A crash fails the test
// by itself (the process dies nonzero).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

#include "check_input.hxx"
#include "check_presence.hxx"
#include "check_session.hxx"
#include "check_snapshot.hxx"

// A corpus seed larger than this is rejected, not read. Seeds are small
// by design; the cap only stops a stray huge file from eating memory in
// a test run.
#define MAX_SEED_SIZE (16u * 1024u * 1024u)

namespace {

int hex_val(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Decode hex text in place: two hex digits per byte, whitespace (the
// trailing newline) skipped. Returns false on malformed input (odd
// digit count or a non-hex character).
bool hex_decode(std::vector<std::uint8_t>& buf, std::size_t& out_len) {
    std::size_t r = 0;
    std::size_t w = 0;
    int hi = -1;
    while (r < buf.size()) {
        const unsigned char c = buf[r++];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        const int v = hex_val(c);
        if (v < 0) return false;
        if (hi < 0) {
            hi = v;
        } else {
            buf[w++] = static_cast<std::uint8_t>((hi << 4) | v);
            hi = -1;
        }
    }
    if (hi >= 0) return false;
    out_len = w;
    return true;
}

bool read_seed(const char* path, std::vector<std::uint8_t>& bytes) {
    // std::ifstream, not std::fopen: MSVC deprecates fopen (C4996,
    // an error under /WX in CI) and the stream API is portable.
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "corpus_replay: cannot open %s\n", path);
        return false;
    }
    std::vector<std::uint8_t> text;
    unsigned char chunk[4096];
    while (in) {
        in.read(reinterpret_cast<char*>(chunk),
                static_cast<std::streamsize>(sizeof(chunk)));
        const std::size_t n = static_cast<std::size_t>(in.gcount());
        if (text.size() + n > MAX_SEED_SIZE) {
            std::fprintf(stderr, "corpus_replay: %s exceeds %u bytes\n", path,
                         MAX_SEED_SIZE);
            return false;
        }
        text.insert(text.end(), chunk, chunk + n);
    }
    std::size_t len = 0;
    if (!hex_decode(text, len)) {
        std::fprintf(stderr, "corpus_replay: %s is not valid hex\n", path);
        return false;
    }
    bytes.assign(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(len));
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <mode> <seed.hex> ...\n",
                     argv[0]);
        return 2;
    }
    bool (*check)(const std::uint8_t*, std::size_t) = nullptr;
    if (std::strcmp(argv[1], "decode") == 0) {
        check = crdt_check_input;
    } else if (std::strcmp(argv[1], "snapshot") == 0) {
        check = crdt_check_snapshot;
    } else if (std::strcmp(argv[1], "session") == 0) {
        check = crdt_check_session;
    } else if (std::strcmp(argv[1], "presence") == 0) {
        check = crdt_check_presence;
    } else {
        std::fprintf(stderr, "corpus_replay: unknown mode %s\n",
                     argv[1]);
        return 2;
    }
    int failures = 0;
    for (int i = 2; i < argc; ++i) {
        std::vector<std::uint8_t> bytes;
        if (!read_seed(argv[i], bytes)) {
            ++failures;
            continue;
        }
        if (!check(bytes.data(), bytes.size())) {
            std::fprintf(stderr, "corpus_replay: invariant failed for %s\n",
                         argv[i]);
            ++failures;
        }
    }
    if (failures != 0) {
        std::fprintf(stderr, "corpus_replay: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("corpus_replay: %d seed(s) ok\n", argc - 2);
    return 0;
}
