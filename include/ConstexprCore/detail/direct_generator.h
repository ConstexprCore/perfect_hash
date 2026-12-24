#ifndef CONSTEXPRCORE_DETAIL_DIRECT_GENERATOR_H
#define CONSTEXPRCORE_DETAIL_DIRECT_GENERATOR_H

// ============================================================================
// Compile-time planner for direct_perfect_hash_map.
//
// A plan answers two questions for one key set:
//   * hash:    which few key bytes (the "feature") pick the slot, and whether a
//              plain bit field of them is enough or a multiply is needed;
//   * compare: how the slot's stored row is matched against the key.
//
// Every accepted plan also proves that the row compare alone decides the
// lookup, so the runtime needs neither a length table nor an empty-slot test:
//   * no input of another length can match a stored row in the slot that input
//     hashes to (length_is_implied);
//   * every empty slot holds a row whose own bytes hash somewhere else
//     (empty_row_picker).
//
// The search is bounded. When it finds nothing, plan.found is false and the
// factories fall back to the classic container.
// ============================================================================

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ConstexprCore::detail {

enum class direct_compare : std::uint8_t {
    masked_word,   // MaxKeyLen <= 8: one zero-padded 64-bit word
    masked_chunks, // zero-padded 16-byte chunks
    windows,       // fixed-width windows that never leave the key; the last one
                   // is anchored at the key's end and may overlap the others
};

enum class direct_feature : std::uint8_t {
    word,  // up to 8 bytes at feature_offset, zeroed past the key's end
    front, // feature_size bytes at feature_offset
    back,  // feature_size bytes ending feature_offset before the key's end
};

struct direct_plan {
    std::uint64_t multiplier{};     // 0: the slot is a bit field of the feature
    std::uint64_t bit_shift{};
    std::uint64_t table_size{};
    std::uint64_t min_len{};
    std::uint64_t max_len{};
    std::uint64_t row_size{};
    std::uint64_t window_size{};
    std::uint64_t window_count{};
    std::uint64_t feature_size{};
    std::uint64_t feature_offset{};
    std::uint64_t length_shift{};
    direct_compare compare{};
    direct_feature feature{};
    bool short_keys_differ{};       // no key equals a zero-padded input shorter than min_len
    bool found{};
    char fill_byte{};               // not the first byte of any key of min_len bytes
};

// Every table up to the small limit is tried before any larger one, even if the
// larger one would avoid a multiply: the rows compete with the caller for L1.
inline constexpr std::uint64_t direct_small_table_bytes = 8192;
inline constexpr std::uint64_t direct_max_table_bytes = 32768;
inline constexpr std::uint64_t direct_max_bit_field_slots = 1024;
inline constexpr std::uint64_t direct_max_slots = direct_max_table_bytes / 8;
inline constexpr std::uint64_t direct_seeds_per_size = 384;

constexpr std::uint64_t direct_load_bytes(const char* p, std::uint64_t count) noexcept {
    std::uint64_t v = 0;
    for (std::uint64_t i = 0; i < count; ++i)
        v |= static_cast<std::uint64_t>(static_cast<unsigned char>(p[i])) << (8 * i);
    return v;
}

// v = feature + (len << length_shift)
constexprcore_really_inline constexpr std::uint64_t direct_slot(const direct_plan& plan, std::uint64_t v) noexcept {
    if (plan.multiplier == 0) return (v >> plan.bit_shift) & (plan.table_size - 1);
    return plan.table_size == 1 ? 0 : (v * plan.multiplier) >> (64 - std::countr_zero(plan.table_size));
}

// v for a key given as plain bytes; the runtime computes it with wide loads.
constexpr std::uint64_t direct_value_of_bytes(const direct_plan& plan, const char* p, std::uint64_t len) noexcept {
    std::uint64_t feature = 0;
    if (plan.feature == direct_feature::word) {
        const std::uint64_t left = len > plan.feature_offset ? len - plan.feature_offset : 0;
        if (left > 0) feature = direct_load_bytes(p + plan.feature_offset, left < 8 ? left : 8);
    } else if (plan.feature == direct_feature::front) {
        feature = direct_load_bytes(p + plan.feature_offset, plan.feature_size);
    } else {
        feature = direct_load_bytes(p + len - plan.feature_size - plan.feature_offset, plan.feature_size);
    }
    return feature + (len << plan.length_shift);
}

// Two ways to keep an out-of-range length from reading the wrong bytes. If
// this returns true, the length only selects a mask, so a too-long key can use
// the all-zero mask. Otherwise the length also moves a load, and the runtime
// swaps in a dummy key instead.
constexpr bool direct_length_only_masks(const direct_plan& plan) noexcept {
    return plan.compare != direct_compare::windows &&
           (plan.feature == direct_feature::word ||
            (plan.feature == direct_feature::front && plan.short_keys_differ));
}

// Bytes covered by the masked chunks; the last chunk may overlap its neighbour.
constexpr std::uint64_t direct_span(const direct_plan& plan) noexcept {
    return plan.max_len < 16 ? 16 : plan.max_len;
}

constexpr std::uint64_t direct_window_start(const direct_plan& plan, std::uint64_t i, std::uint64_t len) noexcept {
    const std::uint64_t last = len - plan.window_size;
    return last < i * plan.window_size ? last : i * plan.window_size;
}

// Windows that cover the feature also fix its bytes. Inputs with equal windows
// then differ in v only by the length term.
constexpr bool direct_feature_in_window(const direct_plan& plan) noexcept {
    return plan.compare == direct_compare::windows && plan.feature_offset + plan.feature_size <= plan.window_size;
}

// v for the only input of `len` bytes whose windows equal those stored for
// `key`. The planner rejects a plan when its slot is the slot of `key` itself.
template <std::size_t Padded>
constexpr std::uint64_t direct_value_of_lookalike(const direct_plan& plan, const char* key, std::uint64_t key_len, std::uint64_t len) noexcept {
    char input[Padded]{};
    const std::uint64_t tail = len - plan.window_size;
    auto matching_byte = [&](std::uint64_t pos) {
        if (pos >= tail) return key[key_len - plan.window_size + pos - tail];
        return key[direct_window_start(plan, pos / plan.window_size, key_len) + pos % plan.window_size];
    };
    for (std::uint64_t i = 0; i < plan.feature_offset + plan.feature_size; ++i) {
        input[i] = matching_byte(i);
        input[len - 1 - i] = matching_byte(len - 1 - i);
    }
    return direct_value_of_bytes(plan, input, len);
}

// Chooses, for every empty slot, a filler row that no input hashing to that
// slot can equal.
template <std::size_t Padded>
struct direct_empty_row_picker {
    static constexpr std::uint64_t CANDIDATES = 32;

    std::uint8_t choice[direct_max_slots]{};
    bool used[direct_max_slots]{};

    static constexpr std::array<char, Padded> candidate_bytes(const direct_plan& plan, std::uint64_t c) noexcept {
        std::array<char, Padded> bytes{};
        for (std::uint64_t i = 0; i < plan.max_len; ++i)
            bytes[i] = static_cast<char>(255 - c * 5 + (c & 3) * i);
        return bytes;
    }

    constexpr bool pick(const direct_plan& plan) {
        const bool masked = plan.compare != direct_compare::windows;
        std::uint64_t remaining = 0;
        for (std::uint64_t s = 0; s < plan.table_size; ++s) remaining += !used[s];
        for (std::uint64_t c = 0; c < CANDIDATES && remaining > 0; ++c) {
            const auto bytes = candidate_bytes(plan, c);
            // A masked input shorter than max_len ends in a zero byte, so a
            // non-zero last byte leaves max_len as the only length to check.
            if (masked && bytes[plan.max_len - 1] == 0) continue;
            const std::uint64_t base = direct_value_of_bytes(plan, bytes.data(), plan.max_len);
            const bool same_feature = masked || direct_feature_in_window(plan);
            bool reachable[direct_max_slots]{};
            for (std::uint64_t len = masked ? plan.max_len : plan.min_len; len <= plan.max_len; ++len)
                reachable[direct_slot(plan, same_feature ? base + ((len - plan.max_len) << plan.length_shift)
                                                         : direct_value_of_lookalike<Padded>(plan, bytes.data(), plan.max_len, len))] = true;
            for (std::uint64_t s = 0; s < plan.table_size; ++s) {
                if (used[s] || reachable[s]) continue;
                used[s] = true;
                choice[s] = static_cast<std::uint8_t>(c);
                --remaining;
            }
        }
        return remaining == 0;
    }
};

template <std::size_t N, std::size_t Padded>
struct direct_planner {
    // Plain arrays: std::array's operator[] is a call, and calls count against
    // the compilers' constexpr step limits.
    char keys[N][Padded]{};
    std::uint64_t lens[N]{};
    // Length without trailing zero bytes: masked to at least this many bytes,
    // an input can still equal the key's zero-padded row.
    std::uint64_t trimmed_lens[N]{};
    std::uint64_t values[N]{};      // direct_slot's input for each key
    std::uint64_t slots[N]{};
    // Inputs of other lengths that would match key i's row: entries
    // [lookalike_end[i - 1], lookalike_end[i]).
    std::uint64_t lookalikes[N * (Padded + 1)]{};
    std::uint64_t lookalike_end[N]{};
    bool lookalikes_ready = false;
    std::uint32_t stamps[direct_max_slots]{};
    std::uint32_t stamp = 0;
    // Table sizes, in slots, that the current pass may use.
    std::uint64_t fewest_slots = 0;
    std::uint64_t most_slots = 0;
    // Units of roughly one key visited. It keeps a hopeless search inside the
    // compilers' default constexpr limits.
    std::uint64_t budget;

    constexpr direct_planner(const std::array<std::string_view, N>& source, std::uint64_t work) : budget{work} {
        for (std::size_t i = 0; i < N; ++i) {
            lens[i] = source[i].size();
            for (std::size_t c = 0; c < source[i].size(); ++c) keys[i][c] = source[i][c];
            trimmed_lens[i] = lens[i];
            while (trimmed_lens[i] > 0 && keys[i][trimmed_lens[i] - 1] == 0) --trimmed_lens[i];
            spend(2 * lens[i]);
        }
    }

    constexpr bool spend(std::uint64_t work) {
        budget = budget > work ? budget - work : 0;
        return budget != 0;
    }

    constexpr bool is_perfect(const direct_plan& plan) {
        ++stamp;
        for (std::size_t i = 0; i < N; ++i) {
            const std::uint64_t s = direct_slot(plan, values[i]);
            if (stamps[s] == stamp) { spend(i + 1); return false; }
            stamps[s] = stamp;
            slots[i] = s;
        }
        spend(N);
        return true;
    }

    constexpr void collect_values(const direct_plan& plan) {
        for (std::size_t i = 0; i < N; ++i) values[i] = direct_value_of_bytes(plan, keys[i], lens[i]);
        lookalikes_ready = false;
        spend(N * 4);
    }

    constexpr void collect_lookalikes(const direct_plan& plan) {
        const bool windows = plan.compare == direct_compare::windows;
        const std::uint64_t shortest = plan.feature == direct_feature::word && !windows ? 0 : plan.min_len;
        const bool same_feature = direct_feature_in_window(plan);
        std::uint64_t count = 0;
        for (std::size_t i = 0; i < N; ++i) {
            const std::uint64_t from = !windows && trimmed_lens[i] > shortest ? trimmed_lens[i] : shortest;
            for (std::uint64_t len = from; len <= plan.max_len; ++len) {
                if (len == lens[i]) continue;
                lookalikes[count++] = same_feature ? values[i] + ((len - lens[i]) << plan.length_shift)
                                    : windows ? direct_value_of_lookalike<Padded>(plan, keys[i], lens[i], len)
                                    : direct_value_of_bytes(plan, keys[i], len);
            }
            lookalike_end[i] = count;
        }
        lookalikes_ready = true;
        spend(count * (same_feature ? 2 : windows ? 24 : 8) + N);
    }

    constexpr bool length_is_implied(const direct_plan& plan) {
        if (!lookalikes_ready) collect_lookalikes(plan);
        std::uint64_t k = 0;
        for (std::size_t i = 0; i < N; ++i)
            for (; k < lookalike_end[i]; ++k)
                if (direct_slot(plan, lookalikes[k]) == slots[i]) { spend(k + i); return false; }
        spend(k + N);
        return true;
    }

    constexpr bool accepts(const direct_plan& plan) {
        if (!is_perfect(plan) || !length_is_implied(plan)) return false;
        direct_empty_row_picker<Padded> picker{};
        for (const std::uint64_t s : slots) picker.used[s] = true;
        spend(plan.table_size + 4 * plan.max_len);
        return picker.pick(plan);
    }

    constexpr bool search_bit_fields(direct_plan& plan) {
        collect_values(plan);
        const std::uint64_t widest = most_slots < direct_max_bit_field_slots ? most_slots : direct_max_bit_field_slots;
        if (fewest_slots > widest) return false;
        // A field that collides in the widest table collides in all of them.
        bool separates[64]{};
        plan.table_size = widest;
        for (plan.bit_shift = 0; plan.bit_shift < 64; ++plan.bit_shift)
            separates[plan.bit_shift] = is_perfect(plan);
        for (plan.table_size = fewest_slots; plan.table_size <= widest; plan.table_size *= 2)
            for (plan.bit_shift = 0; plan.bit_shift < 64; ++plan.bit_shift)
                if (separates[plan.bit_shift] && accepts(plan)) return true;
        plan.bit_shift = 0;
        return false;
    }

    constexpr bool search_multipliers(direct_plan& plan) {
        collect_values(plan);
        for (std::size_t i = 0; i < N; ++i)
            for (std::size_t j = 0; j < i; ++j)
                if (values[i] == values[j]) { spend(N * i / 2); return false; }
        spend(N * N / 2);
        for (plan.table_size = fewest_slots; plan.table_size <= most_slots && plan.table_size <= N * 64; plan.table_size *= 2) {
            std::uint64_t state = plan.table_size;
            for (std::uint64_t seed = 0; seed < direct_seeds_per_size && budget != 0; ++seed) {
                // splitmix64, forced odd
                std::uint64_t m = (state += 0x9E3779B97F4A7C15ULL);
                m = (m ^ (m >> 30)) * 0xBF58476D1CE4E5B9ULL;
                m = (m ^ (m >> 27)) * 0x94D049BB133111EBULL;
                plan.multiplier = (m ^ (m >> 31)) | 1;
                if (accepts(plan)) return true;
            }
        }
        return false;
    }

    constexpr bool search(direct_plan& plan, bool multiply, direct_feature feature, std::uint64_t offset) {
        plan.feature = feature;
        plan.feature_offset = offset;
        for (const std::uint64_t shift : {0, 1, 2, 3, 24, 48}) {
            if (budget == 0) return false;
            plan.length_shift = shift;
            plan.multiplier = 0;
            if (multiply ? search_multipliers(plan) : search_bit_fields(plan)) return true;
        }
        return false;
    }

    // Cheapest lookup first: features that need no dummy key, then one load
    // anywhere in the part every key has, then masked words further in.
    constexpr bool search_features(direct_plan& plan, bool multiply) {
        const bool masked = plan.compare != direct_compare::windows;
        if (masked && plan.window_count == 1) {
            const bool front_costs_a_load = plan.compare == direct_compare::masked_word && multiply;
            if (plan.short_keys_differ && !front_costs_a_load && search(plan, multiply, direct_feature::front, 0)) return true;
            if (search(plan, multiply, direct_feature::word, 0)) return true;
        }
        for (std::uint64_t offset = 0; offset + plan.feature_size <= plan.min_len; ++offset) {
            if (search(plan, multiply, direct_feature::back, offset)) return true;
            if (search(plan, multiply, direct_feature::front, offset)) return true;
        }
        if (plan.compare == direct_compare::masked_chunks)
            for (std::uint64_t offset = 0; offset + 8 <= direct_span(plan) && offset < plan.max_len; ++offset)
                if (search(plan, multiply, direct_feature::word, offset)) return true;
        return false;
    }

    constexpr char find_fill_byte(std::uint64_t min_len) const {
        bool taken[256]{};
        for (std::size_t i = 0; i < N; ++i)
            if (lens[i] == min_len) taken[static_cast<unsigned char>(keys[i][0])] = true;
        std::size_t b = 0;
        while (taken[b]) ++b;       // N <= 255 leaves at least one byte free
        return static_cast<char>(b);
    }

    constexpr direct_plan build() {
        direct_plan plan{};
        plan.min_len = lens[0];
        for (const std::uint64_t len : lens) {
            if (len < plan.min_len) plan.min_len = len;
            if (len > plan.max_len) plan.max_len = len;
        }
        // The classic container handles the empty key and single-byte keys.
        if (plan.min_len == 0 || plan.max_len == 1) return plan;
        plan.fill_byte = find_fill_byte(plan.min_len);
        plan.window_size = std::bit_floor(plan.min_len < 16 ? plan.min_len : 16);
        plan.window_count = (plan.max_len + plan.window_size - 1) / plan.window_size;
        if (plan.window_count <= (plan.window_size == 16 ? 4 : 2)) {
            plan.compare = direct_compare::windows;
            const std::uint64_t bytes = plan.window_count * plan.window_size;
            plan.row_size = std::bit_ceil(bytes < 8 ? 8 : bytes);
        } else if (plan.max_len <= 8) {
            plan.compare = direct_compare::masked_word;
            plan.window_count = 1;
            plan.row_size = 8;
        } else {
            plan.compare = direct_compare::masked_chunks;
            plan.window_size = 16;
            plan.window_count = (plan.max_len + 15) / 16;
            plan.row_size = std::bit_ceil(plan.window_count * 16);
        }
        plan.feature_size = std::bit_floor(plan.min_len < 8 ? plan.min_len : 8);
        plan.short_keys_differ = true;
        for (std::size_t i = 0; i < N; ++i)
            if (trimmed_lens[i] < plan.min_len) plan.short_keys_differ = false;
        fewest_slots = std::bit_ceil(N);
        for (const std::uint64_t bytes : {direct_small_table_bytes, direct_max_table_bytes}) {
            most_slots = bytes / plan.row_size;
            if (fewest_slots > most_slots) continue;
            // Long keys offer hundreds of bit fields; leave most of the work
            // for the multiplies, which are far more likely to succeed.
            const std::uint64_t reserved = budget - budget / 4;
            budget /= 4;
            plan.found = search_features(plan, false);
            budget += reserved;
            plan.found = plan.found || search_features(plan, true);
            if (plan.found) break;
            fewest_slots = most_slots * 2;
        }
        return plan;
    }
};

// The budget keeps every search, successful or not, below Clang's default of
// 2^20 constexpr steps. Copying more key bytes than this would use most of it.
inline constexpr std::uint64_t direct_search_budget = 80000;
inline constexpr std::uint64_t direct_max_key_bytes = 32768;

template <const auto& Keys>
consteval direct_plan direct_build() {
    constexpr std::size_t N = Keys.size();
    constexpr std::size_t Padded = [] {
        std::size_t n = 16;
        for (const auto& k : Keys)
            if (k.size() > n) n = k.size();
        return std::bit_ceil(n);
    }();
    if constexpr (N * Padded > direct_max_key_bytes) return {};
    else return direct_planner<N, Padded>{Keys, direct_search_budget}.build();
}

} // namespace ConstexprCore::detail

#endif // CONSTEXPRCORE_DETAIL_DIRECT_GENERATOR_H
