#include <doctest/doctest.h>
#include <ConstexprCore/perfect_hash.h>

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

// The position-based search tries, for each symbol, the values 0, 1, 2, ...
// and keeps the first safe one. This packs the keys into consecutive slots.
// When that search reaches a dead end, the generator now retries in the same
// table with scattered scans (GPERF_VALUE_SCAN_ATTEMPTS). These tests pin the
// three properties that the change relies on:
//
//   1. a key set that first fit provably cannot place is placed by a retry;
//   2. a key set that only first fit places (keys that tile the table) is
//      still placed, with the same values as before;
//   3. a table that first fit builds is unchanged, value for value.
//
// phf_first_fit_only_tests compiles this file with a single attempt and
// checks that the first key set then fails, so that test 1 means something.

namespace {

constexpr std::string_view LETTERS =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!#";

// ROWS[i] is 48 copies of the i-th letter. Every key below is a prefix of a row.
inline constexpr auto ROWS = []() consteval {
    std::array<std::array<char, 48>, 64> rows{};
    for (std::size_t i = 0; i < 64; ++i)
        for (char& c : rows[i]) c = LETTERS[i];
    return rows;
}();

constexpr std::string_view repeated(std::size_t letter, std::size_t length) {
    return std::string_view(ROWS[letter].data(), length);
}

template <std::size_t N, std::size_t M>
consteval bool fits(const std::array<std::string_view, N>& keys) {
    ConstexprCore::detail::phf_result<N> r{};
    return ConstexprCore::detail::try_compute_phf<N, M>(keys, r);
}

template <std::size_t N, std::size_t M>
consteval ConstexprCore::detail::phf_result<N> solve(const std::array<std::string_view, N>& keys) {
    ConstexprCore::detail::phf_result<N> r{};
    if (!ConstexprCore::detail::try_compute_phf<N, M>(keys, r))
        throw "the position-based search must place these keys";
    return r;
}

// Seventeen letters, each with two keys half a table apart (lengths 1 and 33
// in 64 slots), then one letter with two keys a quarter of a table apart
// (lengths 1 and 17). The search selects the first byte, so each letter moves
// its two keys together. First fit puts the 17 pairs on slots 1..17 and
// 33..49; the free slots are 18..32 and 50..64, and no two of them are 16
// apart. A scattered attempt fails only if the 17 pairs cover all 16 classes
// of slots modulo 16, which a random placement does once in a thousand times.
inline constexpr auto WIDE = []() consteval {
    std::array<std::string_view, 36> keys{};
    for (std::size_t i = 0; i < 17; ++i) {
        keys[2 * i] = repeated(i, 1);
        keys[2 * i + 1] = repeated(i, 33);
    }
    keys[34] = repeated(17, 1);
    keys[35] = repeated(17, 17);
    return keys;
}();

// Thirty-two letters c with the keys c and cc: 64 keys for 64 slots. Each
// letter moves two keys to adjacent slots. First fit lays the pairs side by
// side and fills the table; a search that scatters them jams.
inline constexpr auto TILES = []() consteval {
    std::array<std::string_view, 64> keys{};
    for (std::size_t i = 0; i < 32; ++i) {
        keys[2 * i] = repeated(i, 1);
        keys[2 * i + 1] = repeated(i, 2);
    }
    return keys;
}();

inline constexpr std::array<std::string_view, 6> PROTOCOLS{
    "http", "https", "ftp", "ws", "wss", "file"};

inline constexpr std::array<std::string_view, 100> SP100{
    "AAPL", "ABBV", "ABT", "ACN", "ADBE", "AIG", "AMD", "AMGN", "AMT", "AMZN",
    "AVGO", "AXP", "BA", "BAC", "BK", "BKNG", "BLK", "BMY", "C", "CAT",
    "CHTR", "CL", "CMCSA", "COF", "COP", "COST", "CRM", "CSCO", "CVS", "CVX",
    "DE", "DHR", "DIS", "DOW", "DUK", "EMR", "EXC", "F", "FDX", "GD",
    "GE", "GILD", "GM", "GOOG", "GS", "HD", "HON", "IBM", "INTC", "INTU",
    "ISRG", "JNJ", "JPM", "KHC", "KO", "LIN", "LLY", "LMT", "LOW", "MA",
    "MCD", "MDLZ", "MDT", "MET", "META", "MMM", "MO", "MRK", "MS", "MSFT",
    "NEE", "NFLX", "NKE", "NVDA", "ORCL", "PEP", "PFE", "PG", "PM", "PYPL",
    "QCOM", "RTX", "SBUX", "SCHW", "SO", "SPG", "T", "TGT", "TMO", "TMUS",
    "TSLA", "TXN", "UNH", "UNP", "UPS", "USB", "V", "VZ", "WFC", "WMT"};

} // namespace

TEST_SUITE("value_scan_retry") {

#if !defined(CONSTEXPRCORE_GPERF_VALUE_SCAN_ATTEMPTS) || CONSTEXPRCORE_GPERF_VALUE_SCAN_ATTEMPTS > 1

    TEST_CASE("a scattered retry places keys that first fit cannot") {
        static constexpr auto plan = solve<36, 64>(WIDE);
        static_assert(plan.num_positions == 1 && plan.positions[0] == 0);
        static constexpr ConstexprCore::perfect_hash_set<36, 64, 33> set{WIDE, plan};
        static_assert(set.algorithm_name() == "gperf");
        for (std::size_t i = 0; i < WIDE.size(); ++i) {
            CHECK(set.contains(WIDE[i]));
            CHECK(set.index_of(WIDE[i]) == i);
        }
        for (std::size_t letter = 0; letter < 20; ++letter)
            for (std::size_t length : {2, 16, 18, 32, 34})
                CHECK_FALSE(set.contains(repeated(letter, length)));
    }

    TEST_CASE("the S&P 100 tickers fit in 128 slots") {
        static_assert(fits<100, 128>(SP100));
        static constexpr auto plan = solve<100, 128>(SP100);
        static constexpr ConstexprCore::perfect_hash_set<100, 128, 5> set{SP100, plan};
        for (std::size_t i = 0; i < SP100.size(); ++i) CHECK(set.index_of(SP100[i]) == i);
        CHECK_FALSE(set.contains("ZZZZ"));
        CHECK_FALSE(set.contains("AAPLX"));
    }

#else

    TEST_CASE("first fit alone cannot place these keys") {
        static_assert(!fits<36, 64>(WIDE));
        static_assert(!fits<100, 128>(SP100));
        static_assert(fits<36, 128>(WIDE));
        static_assert(fits<100, 256>(SP100));
    }

#endif

    TEST_CASE("first fit still tiles the table") {
        static constexpr auto plan = solve<64, 64>(TILES);
        static_assert(plan.num_positions == 1 && plan.positions[0] == 0);
        // The i-th pair moves by 2i: attempt 0 is first fit, unchanged.
        static_assert([]() consteval {
            for (std::size_t i = 0; i < 32; ++i)
                if (plan.asso_values[0][static_cast<unsigned char>(LETTERS[i])] != 2 * i) return false;
            return true;
        }());
        static constexpr ConstexprCore::perfect_hash_set<64, 64, 2> set{TILES, plan};
        for (std::size_t i = 0; i < TILES.size(); ++i) CHECK(set.index_of(TILES[i]) == i);
        CHECK_FALSE(set.contains("ab"));
        CHECK_FALSE(set.contains("aaa"));
    }

    TEST_CASE("tables that first fit builds are unchanged") {
        static constexpr auto plan = solve<6, 8>(PROTOCOLS);
        static_assert(plan.num_positions == 1 && plan.positions[0] == 0);
        static_assert(plan.asso_values[0]['f'] == 0);
        static_assert(plan.asso_values[0]['h'] == 1);
        static_assert(plan.asso_values[0]['w'] == 5);
        // http, https, ftp, ws, wss, file land on slots 5, 6, 3, 7, 0, 4.
        static_assert(plan.slot_to_key[5] == 0 && plan.slot_to_key[6] == 1 && plan.slot_to_key[3] == 2);
        static_assert(plan.slot_to_key[7] == 3 && plan.slot_to_key[0] == 4 && plan.slot_to_key[4] == 5);
        static constexpr ConstexprCore::perfect_hash_set<6, 8, 5> set{PROTOCOLS, plan};
        CHECK(set.contains("wss"));
        CHECK_FALSE(set.contains("htxp"));
    }
}
