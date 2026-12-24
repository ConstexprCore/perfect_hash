// make_perfect_map lookups that could only go wrong if the compare were not
// exact. The direct container keeps neither key lengths nor an empty-slot
// marker: the planner proves that a row match implies a hit. These probes
// attack that proof with inputs that share a key's first and last bytes at
// other lengths, keys that differ only in trailing zero bytes, and inputs that
// end at an unmapped page. The same probes must hold for the classic
// container, so they run on every target.
#include <ostream>
#include <doctest/doctest.h>
#include <ConstexprCore/perfect_hash.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

using ConstexprCore::kv;
using ConstexprCore::make_perfect_map;

namespace {

template <typename... KVs>
struct key_set {
    static constexpr auto map = make_perfect_map<KVs...>();
    static constexpr std::array<std::string_view, sizeof...(KVs)> keys{KVs::key...};
    static constexpr std::array<int, sizeof...(KVs)> values{KVs::value...};
};

// Masked word, slot from the first bytes.
using protocols = key_set<kv<"http", 0>, kv<"https", 1>, kv<"ftp", 2>, kv<"ws", 3>, kv<"wss", 4>, kv<"file", 5>>;
// Masked word, slot from the whole word.
using growing = key_set<kv<"a", 1>, kv<"ab", 2>, kv<"abc", 3>, kv<"abcd", 4>, kv<"abcde", 5>, kv<"abcdefgh", 6>>;
// Keys that masking alone cannot tell apart.
using zero_tails = key_set<kv<"a", 1>, kv<"a\0", 2>, kv<"a\0\0", 3>, kv<"\0", 4>, kv<"\0\0", 5>, kv<"b\0c", 6>>;
// Masked chunks: one, then two.
using headers = key_set<
    kv<"Accept", 0>, kv<"Accept-Encoding", 1>, kv<"Authorization", 2>, kv<"Cache-Control", 3>, kv<"Connection", 4>,
    kv<"Content-Length", 5>, kv<"Content-Type", 6>, kv<"Cookie", 7>, kv<"Date", 8>, kv<"Host", 9>, kv<"TE", 10>, kv<"Via", 11>>;
using counters = key_set<
    kv<"total_items", 0>, kv<"successful_operations", 1>, kv<"failed_operations", 2>, kv<"warnings", 3>, kv<"errors", 4>,
    kv<"retries", 5>, kv<"bytes_processed", 6>, kv<"records_read", 7>, kv<"records_matched", 8>, kv<"records_written", 9>>;
// Overlapping windows: 2, 8 and 16 bytes wide.
using narrow_windows = key_set<kv<"ab", 1>, kv<"abc", 2>, kv<"abcd", 3>, kv<"zz", 4>>;
using mime_types = key_set<
    kv<"text/html", 0>, kv<"text/plain", 1>, kv<"text/css", 2>, kv<"image/png", 3>, kv<"image/jpeg", 4>, kv<"image/gif", 5>,
    kv<"image/webp", 6>, kv<"audio/mpeg", 7>, kv<"video/mp4", 8>, kv<"font/woff2", 9>, kv<"application/json", 10>>;
using class_names = key_set<
    kv<"java.lang.IllegalStateException", 0>, kv<"java.lang.IllegalArgumentException", 1>,
    kv<"java.util.concurrent.ConcurrentHashMap", 2>, kv<"java.util.concurrent.atomic.AtomicInteger", 3>,
    kv<"java.util.concurrent.atomic.AtomicReferenceFieldUpdater", 4>, kv<"java.util.LinkedHashMap", 5>>;
using one_length = key_set<kv<"GET ", 0>, kv<"PUT ", 1>, kv<"POST", 2>, kv<"HEAD", 3>>;
using single_key = key_set<kv<"only", 7>>;
using byte_range = key_set<kv<"b", 1>, kv<"a", 0>, kv<"d", 3>, kv<"c", 2>>;
using top_bytes = key_set<kv<"\xFE", 1>, kv<"\xFF", 2>>;
// These stay on the classic container.
using scattered_bytes = key_set<kv<"a", 1>, kv<"c", 2>, kv<"z", 3>>;
using with_empty_key = key_set<kv<"", 1>, kv<"x", 2>, kv<"longer", 3>>;

#if CONSTEXPRCORE_USE_DIRECT_MAP
static_assert(protocols::map.algorithm_name() == "direct");
static_assert(growing::map.algorithm_name() == "direct");
static_assert(headers::map.algorithm_name() == "direct");
static_assert(counters::map.algorithm_name() == "direct");
static_assert(narrow_windows::map.algorithm_name() == "direct");
static_assert(mime_types::map.algorithm_name() == "direct");
static_assert(class_names::map.algorithm_name() == "direct");
static_assert(byte_range::map.algorithm_name() == "direct-byte-range");
static_assert(scattered_bytes::map.algorithm_name() == "gperf");
#endif

// The compile-time path is separate code.
static_assert(protocols::map.lookup("https") == 1 && !protocols::map.contains("httpss") && !protocols::map.contains(""));
static_assert(mime_types::map.lookup("application/json") == 10 && !mime_types::map.contains("application/jso"));
static_assert(counters::map.lookup("errors") == 4 && !counters::map.contains("error"));
static_assert(byte_range::map.lookup("c") == 2 && !byte_range::map.contains("e") && !byte_range::map.contains("aa"));

// The type of lookup() does not depend on the container.
static_assert(std::is_same_v<decltype(protocols::map.lookup("")), decltype(with_empty_key::map.lookup(""))>);

// A page whose end borders an unmapped page, or a plain buffer elsewhere.
struct page_end {
#if defined(__unix__) || defined(__APPLE__)
    std::size_t page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    char* base = static_cast<char*>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    page_end() {
        REQUIRE(base != MAP_FAILED);
        REQUIRE(mprotect(base + page, page, PROT_NONE) == 0);
    }
    ~page_end() { munmap(base, 2 * page); }
    char* end() { return base + page; }
#else
    std::vector<char> base = std::vector<char>(4096);
    page_end() = default;
    char* end() { return base.data() + base.size(); }
#endif
    page_end(const page_end&) = delete;
};

template <typename Set>
struct prober {
    page_end guard{};
    std::size_t failures = 0;

    prober() {}

    void check_view(std::string_view probe) {
        const auto it = std::find(Set::keys.begin(), Set::keys.end(), probe);
        const auto found = Set::map.lookup(probe);
        const bool expected = it != Set::keys.end();
        const bool ok = found.has_value() == expected && Set::map.contains(probe) == expected &&
                        (!expected || *found == Set::values[static_cast<std::size_t>(it - Set::keys.begin())]);
        if (!ok && ++failures <= 5) {
            CAPTURE(probe);
            CAPTURE(probe.size());
            CHECK(ok);
        }
    }

    void check(const std::string& probe) {
        char* p = guard.end() - probe.size();
        std::memcpy(p, probe.data(), probe.size());
        check_view({p, probe.size()});
        // Surrounded by other bytes, away from any page end.
        std::array<char, 256> noisy;
        noisy.fill('a');
        std::memcpy(noisy.data() + 64, probe.data(), probe.size());
        check_view({noisy.data() + 64, probe.size()});
    }

    void run() {
        check_view({});
        for (const std::string_view view : Set::keys) {
            const std::string key{view};
            for (std::size_t head = 0; head <= key.size(); ++head)
                for (std::size_t tail = 0; tail <= key.size(); ++tail)
                    check(key.substr(0, head) + key.substr(key.size() - tail));
            for (const char c : {'\0', 'a', '\xFF'}) {
                std::string longer = key;
                for (int i = 0; i < 70; ++i) check(longer += c);
            }
            for (std::size_t i = 0; i < key.size(); ++i) {
                std::string changed = key;
                for (int b = 0; b < 256; ++b) {
                    changed[i] = static_cast<char>(b);
                    check(changed);
                }
            }
        }
        for (int b = 0; b < 256; ++b)
            for (std::size_t len = 1; len < 80; ++len) check(std::string(len, static_cast<char>(b)));
        // Short inputs dense in zero bytes and in letters the keys use.
        std::uint64_t state = 42;
        for (int i = 0; i < 20000; ++i) {
            auto next = [&] { return (state = state * 6364136223846793005ULL + 1442695040888963407ULL) >> 33; };
            std::string probe(next() % 24, '\0');
            for (char& c : probe) c = next() % 3 == 0 ? '\0' : static_cast<char>('a' + next() % 4);
            check(probe);
        }
        CHECK(failures == 0);
    }
};

} // namespace

TEST_CASE_TEMPLATE("make_perfect_map is exact for inputs that resemble its keys", Set,
                   protocols, growing, zero_tails, headers, counters, narrow_windows, mime_types,
                   class_names, one_length, single_key, byte_range, top_bytes, scattered_bytes, with_empty_key) {
    prober<Set>{}.run();
}

TEST_CASE("make_perfect_map sees bytes written just before the lookup") {
    // The lookup passes the key's address through inline assembly on x86-64;
    // the compiler must still order these stores before it.
    for (int round = 0; round < 2; ++round) {
        char local[8];
        std::memcpy(local, round == 0 ? "GET " : "HEAD", 4);
        CHECK(one_length::map.lookup({local, 4}) == (round == 0 ? 0 : 3));
        local[0] = 'X';
        CHECK_FALSE(one_length::map.contains({local, 4}));
        char word[16] = "text/css";
        CHECK(mime_types::map.lookup({word, 8}) == 2);
        word[7] = '!';
        CHECK_FALSE(mime_types::map.contains({word, 8}));
    }
}
