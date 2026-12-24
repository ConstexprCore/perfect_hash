#ifndef CONSTEXPRCORE_DIRECT_PERFECT_HASH_H
#define CONSTEXPRCORE_DIRECT_PERFECT_HASH_H

// ============================================================================
// direct_perfect_hash_map: the x86-64 map behind make_perfect_map.
//
// The classic lookup reads association tables to find the slot, then checks
// the key bytes and the length. Here the planner (detail/direct_generator.h)
// finds a hash that needs no table, and proves at compile time that comparing
// the row is enough:
//
//     load key bytes -> bit field or multiply -> slot
//     compare the row at that slot -> hit or miss (the only branch that
//                                     depends on the key's contents)
//
// An out-of-range length must not become a second, unpredictable branch, so it
// is handled with a cmov. Compilers turn the equivalent ternaries back into
// branches, which is why those few instructions are inline assembly.
//
// Measured on x86-64 with GCC and Clang only; other targets keep the classic
// container. Define CONSTEXPRCORE_USE_DIRECT_MAP to 0 to opt out.
// ============================================================================

#include <ConstexprCore/detail/sse2_compare.h>

#ifndef CONSTEXPRCORE_USE_DIRECT_MAP
#if CONSTEXPRCORE_HAS_SSE2 && defined(__GNUC__) && defined(__x86_64__) && __SIZEOF_POINTER__ == 8
#define CONSTEXPRCORE_USE_DIRECT_MAP 1
#else
#define CONSTEXPRCORE_USE_DIRECT_MAP 0
#endif
#endif

#if CONSTEXPRCORE_USE_DIRECT_MAP

#include <ConstexprCore/detail/direct_generator.h>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

#if defined(__SANITIZE_ADDRESS__)
#define CONSTEXPRCORE_DIRECT_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CONSTEXPRCORE_DIRECT_ASAN 1
#endif
#endif
#ifndef CONSTEXPRCORE_DIRECT_ASAN
#define CONSTEXPRCORE_DIRECT_ASAN 0
#endif

namespace ConstexprCore {

namespace detail {

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif

template <std::size_t Bytes>
constexprcore_really_inline std::uint64_t direct_load(const char* p) noexcept {
    using word_t = std::conditional_t<Bytes == 1, std::uint8_t,
                   std::conditional_t<Bytes == 2, std::uint16_t,
                   std::conditional_t<Bytes == 4, std::uint32_t, std::uint64_t>>>;
    static_assert(sizeof(word_t) == Bytes);
    word_t v;
    std::memcpy(&v, p, Bytes);
    return v;
}

// Is the object at p known to be shorter than Span? The optimizer may fold a
// read past such an object (see page_safe_load_16), so it has to be copied
// first. AddressSanitizer builds always copy, to report no false positives.
// This is a constant and adds no runtime check.
template <std::size_t Span>
constexprcore_really_inline bool direct_known_short(const char* p) noexcept {
    return CONSTEXPRCORE_DIRECT_ASAN || __builtin_object_size(p, 0) < Span;
}

// Could reading [p, p + Span) fault?
template <std::size_t Span>
constexprcore_really_inline bool direct_crosses_page(const char* p) noexcept {
    return (reinterpret_cast<std::uintptr_t>(p) & 4095) > 4096 - Span;
}

// Address arithmetic that may leave the C++ object; see sse2_mapped_offset.
constexprcore_really_inline const char* direct_offset(const char* p, std::size_t off) noexcept {
    return reinterpret_cast<const char*>(reinterpret_cast<std::uintptr_t>(p) + off);
}

// Bytes [off, off + 8) of a key of len bytes, zero-padded, reading nothing past
// the key's end. It may read up to 8 bytes before p, so p must be more than 8
// bytes into its page.
constexprcore_really_inline std::uint64_t direct_load_word_at_page_end(const char* p, std::uint64_t off, std::uint64_t len) noexcept {
    const auto wanted = static_cast<std::int64_t>(off);
    const auto last = static_cast<std::int64_t>(len) - 8;
    const std::int64_t from = last < wanted ? last : wanted;
    const std::int64_t excess = wanted - from < 8 ? wanted - from : 8;
    // Two shifts, because one shift by 64 bits would not clear the word.
    return direct_load<8>(direct_offset(p, static_cast<std::size_t>(from))) >> (4 * excess) >> (4 * excess);
}

struct direct_key {
    const char* data;
    std::uint64_t len;
};

// Lengths outside [MinLen, MaxLen] become `dummy`, a key of MinLen bytes that
// is not in the set. The bounds are one past the limit so that the select is a
// cmovae: cmova also needs the zero flag, an extra micro-op on Intel.
template <std::uint64_t MinLen, std::uint64_t MaxLen>
constexprcore_really_inline direct_key direct_select_key(const char* p, std::uint64_t len, const char* dummy) noexcept {
    if constexpr (MinLen == MaxLen) {
        __asm__("cmp{q}\t{%[limit], %[len]|%[len], %[limit]}\n\t"
                "cmovne{q}\t{%[dummy], %[p]|%[p], %[dummy]}"
                : [p] "+r"(p) : [len] "r"(len), [dummy] "r"(dummy), [limit] "e"(MinLen) : "cc");
        return {p, MinLen};
    } else {
        __asm__("cmp{q}\t{%[limit], %[delta]|%[delta], %[limit]}\n\t"
                "cmovae{q}\t{%[dummy], %[p]|%[p], %[dummy]}\n\t"
                "cmovae{q}\t{%[shortest], %[len]|%[len], %[shortest]}"
                : [p] "+&r"(p), [len] "+r"(len)
                : [delta] "r"(len - MinLen), [dummy] "r"(dummy), [shortest] "r"(MinLen), [limit] "e"(MaxLen - MinLen + 1)
                : "cc");
        return {p, len};
    }
}

template <std::uint64_t MaxLen>
constexprcore_really_inline std::uint64_t direct_zero_if_too_long(std::uint64_t len) noexcept {
    __asm__("cmp{q}\t{%[limit], %[len]|%[len], %[limit]}\n\t"
            "cmovae{q}\t{%[zero], %[len]|%[len], %[zero]}"
            : [len] "+r"(len) : [zero] "r"(std::uint64_t{0}), [limit] "e"(MaxLen + 1) : "cc");
    return len;
}

// Returns v, but the optimizer cannot tell. Among other things this stops GCC
// from moving the two scalar window compares into a vector register, which
// costs more than it saves.
constexprcore_really_inline std::uint64_t direct_keep_scalar(std::uint64_t v) noexcept {
    __asm__("" : "+r"(v));
    return v;
}

inline constexpr std::uint64_t direct_word_masks[9] = {
    0x0ULL, 0xFFULL, 0xFFFFULL, 0xFFFFFFULL, 0xFFFFFFFFULL,
    0xFFFFFFFFFFULL, 0xFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFULL, ~0ULL,
};

// Span bytes of 0xFF, then Span zero bytes: reading at Span - len gives the
// mask for a key of len bytes.
template <std::size_t Span>
struct direct_sliding_mask {
    alignas(64) char bytes[Span * 2]{};
    consteval direct_sliding_mask() noexcept {
        for (std::size_t i = 0; i < Span; ++i) bytes[i] = static_cast<char>(0xFF);
    }
};
template <std::size_t Span>
inline constexpr direct_sliding_mask<Span> direct_sliding_mask_v{};

// Masks for the 8 bytes at feature_offset, indexed by key length.
template <direct_plan Plan>
struct direct_feature_masks {
    std::uint64_t words[Plan.max_len + 1]{};
    consteval direct_feature_masks() noexcept {
        for (std::uint64_t len = Plan.feature_offset + 1; len <= Plan.max_len; ++len)
            words[len] = direct_word_masks[len - Plan.feature_offset < 8 ? len - Plan.feature_offset : 8];
    }
};
template <direct_plan Plan>
inline constexpr direct_feature_masks<Plan> direct_feature_masks_v{};

// Where row byte i comes from in a zero-padded key of len bytes, or `none`.
template <direct_plan Plan>
constexpr std::uint64_t direct_row_source(std::uint64_t i, std::uint64_t len, std::uint64_t none) noexcept {
    if (Plan.compare == direct_compare::masked_word) return i;
    const std::uint64_t w = i / Plan.window_size;
    if (w >= Plan.window_count) return none;
    if (Plan.compare == direct_compare::windows)
        return direct_window_start(Plan, w, len) + i % Plan.window_size;
    return (w * 16 < direct_span(Plan) - 16 ? w * 16 : direct_span(Plan) - 16) + i % 16;
}

template <direct_plan Plan, std::uint64_t I>
constexprcore_really_inline std::uint64_t direct_window_offset(std::uint64_t len) noexcept {
    if constexpr ((I + 1) * Plan.window_size <= Plan.min_len) return I * Plan.window_size;
    else if constexpr (I + 1 == Plan.window_count) return len - Plan.window_size;
    else return direct_window_start(Plan, I, len);
}

template <direct_plan Plan, std::uint64_t I = 0>
constexprcore_really_inline std::uint64_t direct_scalar_diff(const char* p, const char* row, std::uint64_t len) noexcept {
    const std::uint64_t key = direct_keep_scalar(direct_load<Plan.window_size>(p + direct_window_offset<Plan, I>(len)));
    const std::uint64_t diff = key ^ direct_load<Plan.window_size>(row + I * Plan.window_size);
    if constexpr (I + 1 < Plan.window_count) return diff | direct_scalar_diff<Plan, I + 1>(p, row, len);
    else return diff;
}

template <direct_plan Plan, std::uint64_t I = 0>
constexprcore_really_inline __m128i direct_window_eq(const char* p, const char* row, std::uint64_t len) noexcept {
    const __m128i eq = _mm_cmpeq_epi8(sse2_load_mapped_16(p + direct_window_offset<Plan, I>(len)),
                                      sse2_load_mapped_16(row + I * 16));
    if constexpr (I + 1 < Plan.window_count) return _mm_and_si128(eq, direct_window_eq<Plan, I + 1>(p, row, len));
    else return eq;
}

template <direct_plan Plan, std::uint64_t I = 0>
constexprcore_really_inline __m128i direct_masked_eq(const char* p, const char* mask, const char* row) noexcept {
    constexpr std::uint64_t off = direct_row_source<Plan>(I * 16, 0, 0);
    const __m128i key = _mm_and_si128(sse2_load_mapped_16(direct_offset(p, off)), sse2_load_mapped_16(mask + off));
    const __m128i eq = _mm_cmpeq_epi8(key, sse2_load_mapped_16(row + I * 16));
    if constexpr (I + 1 < Plan.window_count) return _mm_and_si128(eq, direct_masked_eq<Plan, I + 1>(p, mask, row));
    else return eq;
}

// direct_masked_eq for a key that ends near a page end, 8 bytes at a time.
template <direct_plan Plan, std::uint64_t I = 0>
constexprcore_really_inline std::uint64_t direct_page_end_diff(const char* p, const char* row, std::uint64_t len) noexcept {
    constexpr std::uint64_t off = direct_row_source<Plan>(I * 8, 0, 0);
    const std::uint64_t diff = direct_load_word_at_page_end(p, off, len) ^ direct_load<8>(row + I * 8);
    if constexpr (I + 1 < Plan.window_count * 2) return diff | direct_page_end_diff<Plan, I + 1>(p, row, len);
    else return diff;
}

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

} // namespace detail

template <std::size_t N, typename ValueT, detail::direct_plan Plan>
struct direct_perfect_hash_map {
    static_assert(Plan.found, "direct_perfect_hash_map needs a successful plan");

    using value_t = std::remove_const_t<ValueT>;
    static constexpr std::size_t TABLE_SIZE = Plan.table_size;
    static constexpr std::size_t SPAN = detail::direct_span(Plan);
    static constexpr std::size_t PADDED = std::bit_ceil(SPAN);
    static constexpr std::size_t NO_SLOT = ~std::size_t{0};

    alignas(64) std::array<std::array<char, Plan.row_size>, TABLE_SIZE> rows_{};
    std::array<value_t, TABLE_SIZE> slot_values_{};
    alignas(16) std::array<char, PADDED> dummy_key_{};  // stands in for keys of impossible length

    consteval direct_perfect_hash_map(const std::array<std::string_view, N>& keys,
                                      const std::array<ValueT, N>& values) {
        for (std::size_t c = 0; c < Plan.min_len; ++c) dummy_key_[c] = Plan.fill_byte;
        detail::direct_empty_row_picker<PADDED> picker{};
        std::array<bool, TABLE_SIZE> used{};
        for (std::size_t i = 0; i < N; ++i) {
            std::array<char, PADDED> padded{};
            for (std::size_t c = 0; c < keys[i].size(); ++c) padded[c] = keys[i][c];
            const std::size_t slot = detail::direct_slot(Plan, detail::direct_value_of_bytes(Plan, padded.data(), keys[i].size()));
            if (used[slot]) throw "direct_perfect_hash_map: slot collision";
            used[slot] = picker.used[slot] = true;
            slot_values_[slot] = values[i];
            rows_[slot] = make_row_(padded, keys[i].size());
        }
        if (!picker.pick(Plan)) throw "direct_perfect_hash_map: an empty slot is reachable";
        for (std::size_t s = 0; s < TABLE_SIZE; ++s)
            if (!used[s])
                rows_[s] = make_row_(picker.candidate_bytes(Plan, picker.choice[s]), Plan.max_len);
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept { return N; }

    [[nodiscard]] constexpr std::size_t table_size() const noexcept { return TABLE_SIZE; }

    [[nodiscard]] constexpr std::string_view algorithm_name() const noexcept { return "direct"; }

    [[nodiscard]] constexpr std::string algorithm_description() const {
        std::string desc = "direct: v = ";
        const std::string offset = std::to_string(Plan.feature_offset);
        if (Plan.feature == detail::direct_feature::word)
            desc += "bytes [" + offset + ", " + offset + " + 8) zero-padded";
        else
            desc += std::to_string(Plan.feature_size) + " byte(s) " + offset +
                    (Plan.feature == detail::direct_feature::front ? " from the start" : " before the end");
        desc += " + (len << " + std::to_string(Plan.length_shift) + "); slot = ";
        if (Plan.multiplier == 0)
            desc += "(v >> " + std::to_string(Plan.bit_shift) + ") & " + std::to_string(TABLE_SIZE - 1);
        else
            desc += "top " + std::to_string(std::countr_zero(TABLE_SIZE)) + " bits of v * " + std::to_string(Plan.multiplier);
        desc += "; verify = ";
        if (Plan.compare == detail::direct_compare::masked_word) return desc + "masked word";
        return desc + std::to_string(Plan.window_count) + " x " + std::to_string(Plan.window_size) + "B " +
               (Plan.compare == detail::direct_compare::windows ? "windows" : "masked chunks");
    }

    [[nodiscard]] constexpr constexprcore_really_inline bool contains(std::string_view key) const noexcept {
        return find_slot_(key) != NO_SLOT;
    }

    [[nodiscard]] constexpr constexprcore_really_inline std::optional<ValueT> lookup(std::string_view key) const noexcept {
        const std::size_t slot = find_slot_(key);
        if (slot == NO_SLOT) return std::nullopt;
        return slot_values_[slot];
    }

    static consteval std::array<char, Plan.row_size> make_row_(const std::array<char, PADDED>& key, std::size_t len) {
        std::array<char, Plan.row_size> row{};
        for (std::size_t i = 0; i < Plan.row_size; ++i) {
            const std::size_t from = detail::direct_row_source<Plan>(i, len, PADDED);
            if (from < PADDED) row[i] = key[from];
        }
        return row;
    }

    [[nodiscard]] constexpr constexprcore_really_inline std::size_t find_slot_(std::string_view key) const noexcept {
        if consteval {
            return find_slot_consteval_(key);
        } else {
            const char* p = key.data();
            std::uint64_t len = key.size();
            if constexpr (detail::direct_length_only_masks(Plan)) {
                // An empty view may have a null data pointer.
                if (len == 0) [[unlikely]] return NO_SLOT;
                len = detail::direct_zero_if_too_long<Plan.max_len>(len);
            } else {
                const auto k = detail::direct_select_key<Plan.min_len, Plan.max_len>(p, len, dummy_key_.data());
                p = k.data;
                len = k.len;
            }
            if constexpr (Plan.compare == detail::direct_compare::windows) {
                const std::size_t slot = detail::direct_slot(Plan, load_feature_(p, len) + (len << Plan.length_shift));
                const char* row = rows_[slot].data();
                if constexpr (Plan.window_size == 16)
                    return _mm_movemask_epi8(detail::direct_window_eq<Plan>(p, row, len)) == 0xFFFF ? slot : NO_SLOT;
                else
                    return detail::direct_keep_scalar(detail::direct_scalar_diff<Plan>(p, row, len)) == 0 ? slot : NO_SLOT;
            } else if constexpr (Plan.compare == detail::direct_compare::masked_word) {
                return find_masked_word_(p, len);
            } else {
                return find_masked_chunks_(p, len);
            }
        }
    }

    [[nodiscard]] constexpr std::size_t find_slot_consteval_(std::string_view key) const noexcept {
        if (key.size() < Plan.min_len || key.size() > Plan.max_len) return NO_SLOT;
        const std::size_t slot = detail::direct_slot(Plan, detail::direct_value_of_bytes(Plan, key.data(), key.size()));
        for (std::size_t i = 0; i < Plan.row_size; ++i) {
            const std::size_t from = detail::direct_row_source<Plan>(i, key.size(), PADDED);
            if (rows_[slot][i] != (from < key.size() ? key[from] : '\0')) return NO_SLOT;
        }
        return slot;
    }

    static constexprcore_really_inline std::uint64_t load_feature_(const char* p, std::uint64_t len) noexcept {
        if constexpr (Plan.feature == detail::direct_feature::word)
            return detail::direct_load<8>(detail::direct_offset(p, Plan.feature_offset)) & detail::direct_feature_masks_v<Plan>.words[len];
        else if constexpr (Plan.feature == detail::direct_feature::front)
            return detail::direct_load<Plan.feature_size>(p + Plan.feature_offset);
        else
            return detail::direct_load<Plan.feature_size>(p + len - Plan.feature_size - Plan.feature_offset);
    }

    [[nodiscard]] constexprcore_really_inline std::size_t find_masked_word_(const char* p, std::uint64_t len) const noexcept {
        constexpr bool FRONT = Plan.feature == detail::direct_feature::front;
        std::uint64_t word, feature;
        if (detail::direct_known_short<8>(p)) {
            char copy[8] = {};
            for (std::uint64_t i = 0; i < len; ++i) copy[i] = p[i];
            word = detail::direct_load<8>(copy);
            feature = FRONT ? word & detail::direct_word_masks[Plan.feature_size] : word;
        } else if (detail::direct_crosses_page<8>(p)) [[unlikely]] {
            // The 8 bytes that end where the key ends: either they lie in p's
            // page, or the key itself reaches the next one. A copy loop would
            // become a memcpy call, and its spills slow the common path.
            const std::uint64_t tail = detail::direct_load<8>(detail::direct_offset(p, len - 8));
            word = (tail >> ((64 - 8 * len) & 63)) & detail::direct_word_masks[len];
            feature = FRONT ? word & detail::direct_word_masks[Plan.feature_size] : word;
        } else {
            word = detail::direct_load<8>(p) & detail::direct_word_masks[len];
            // The front bytes alone give the slot, so the row load can start
            // without waiting for the mask.
            if constexpr (FRONT) feature = detail::direct_load<Plan.feature_size>(p);
            else feature = word;
        }
        const std::size_t slot = detail::direct_slot(Plan, feature + (len << Plan.length_shift));
        return detail::direct_load<8>(rows_[slot].data()) == word ? slot : NO_SLOT;
    }

    [[nodiscard]] constexprcore_really_inline std::size_t find_masked_chunks_(const char* p, std::uint64_t len) const noexcept {
        alignas(16) char copy[SPAN];
        if (detail::direct_known_short<SPAN>(p)) {
            std::memset(copy, 0, SPAN);
            for (std::uint64_t i = 0; i < len; ++i) copy[i] = p[i];
            p = copy;
        } else if (detail::direct_crosses_page<SPAN>(p)) [[unlikely]] {
            // No copy to the stack: reading one back in larger pieces than it
            // was written in would stall.
            // The length is hidden so that GCC does not compute len << shift
            // before the branch for both paths, which slows the common one.
            len = detail::direct_keep_scalar(len);
            std::uint64_t feature;
            if constexpr (Plan.feature == detail::direct_feature::back) {
                feature = load_feature_(p, len);
            } else {
                feature = detail::direct_load_word_at_page_end(p, Plan.feature_offset, len);
                if constexpr (Plan.feature == detail::direct_feature::front) feature &= detail::direct_word_masks[Plan.feature_size];
            }
            const std::size_t slot = detail::direct_slot(Plan, feature + (len << Plan.length_shift));
            return detail::direct_page_end_diff<Plan>(p, rows_[slot].data(), len) == 0 ? slot : NO_SLOT;
        }
        const std::size_t slot = detail::direct_slot(Plan, load_feature_(p, len) + (len << Plan.length_shift));
        const char* mask = detail::direct_sliding_mask_v<SPAN>.bytes + SPAN - len;
        return _mm_movemask_epi8(detail::direct_masked_eq<Plan>(p, mask, rows_[slot].data())) == 0xFFFF ? slot : NO_SLOT;
    }
};

// Keys that are single bytes forming one contiguous range (a-z, 0-9): one
// compare covers both the byte and the length.
template <std::size_t N, typename ValueT, std::uint8_t Lowest>
struct direct_byte_range_map {
    std::array<std::remove_const_t<ValueT>, N> values_{};

    consteval direct_byte_range_map(const std::array<std::string_view, N>& keys, const std::array<ValueT, N>& values) {
        for (std::size_t i = 0; i < N; ++i)
            values_[static_cast<unsigned char>(keys[i][0]) - Lowest] = values[i];
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept { return N; }

    [[nodiscard]] constexpr std::size_t table_size() const noexcept { return N; }

    [[nodiscard]] constexpr std::string_view algorithm_name() const noexcept { return "direct-byte-range"; }

    [[nodiscard]] constexpr std::string algorithm_description() const {
        return "direct-byte-range: slot = key[0] + 256 * (len - 1) - " + std::to_string(Lowest) + "; hit if slot < " + std::to_string(N);
    }

    [[nodiscard]] constexpr constexprcore_really_inline bool contains(std::string_view key) const noexcept {
        return !key.empty() && index_(key) < N;
    }

    [[nodiscard]] constexpr constexprcore_really_inline std::optional<ValueT> lookup(std::string_view key) const noexcept {
        if (key.empty()) [[unlikely]] return std::nullopt;
        const std::uint64_t i = index_(key);
        if (i >= N) return std::nullopt;
        return values_[i];
    }

    // key[0] + 256 * (len - 1) - Lowest. No real length is large enough for
    // the product to wrap back into the range.
    static constexpr constexprcore_really_inline std::uint64_t index_(std::string_view key) noexcept {
        const std::uint64_t byte = static_cast<unsigned char>(key.data()[0]);
        const std::uint64_t len = key.size();
        if consteval {
            return byte + 256 * (len - 1) - Lowest;
        } else {
            // One imul and one lea; compilers emit a longer shift/add chain.
            std::uint64_t i;
            __asm__("imul{q}\t{$256, %[len], %[i]|%[i], %[len], 256}\n\t"
                    "lea{q}\t{%c[off](%[i],%[byte]), %[i]|%[i], [%[i]+%[byte]+%c[off]]}"
                    : [i] "=&r"(i)
                    : [len] "r"(len), [byte] "r"(byte), [off] "i"(-256 - static_cast<std::int64_t>(Lowest))
                    : "cc");
            return i;
        }
    }
};

namespace detail {

template <std::size_t N>
consteval std::uint8_t direct_lowest_byte(const std::array<std::string_view, N>& keys) {
    std::uint8_t lowest = 255;
    for (const auto& k : keys) {
        const auto b = static_cast<std::uint8_t>(k.empty() ? 0 : k[0]);
        if (b < lowest) lowest = b;
    }
    return lowest;
}

// Single bytes that fill [lowest, lowest + N) exactly once each.
template <std::size_t N>
consteval bool direct_is_byte_range(const std::array<std::string_view, N>& keys) {
    const std::size_t lowest = direct_lowest_byte(keys);
    std::array<bool, N> seen{};
    for (const auto& k : keys) {
        if (k.size() != 1) return false;
        const std::size_t i = static_cast<unsigned char>(k[0]) - lowest;
        if (i >= N || seen[i]) return false;
        seen[i] = true;
    }
    return true;
}

} // namespace detail

} // namespace ConstexprCore

#endif // CONSTEXPRCORE_USE_DIRECT_MAP

#endif // CONSTEXPRCORE_DIRECT_PERFECT_HASH_H
