#pragma once
/**
 * @file hash_utils.hpp
 * @brief Small, stable 64-bit hashing utilities used across the project.
 *
 * These helpers provide:
 * - Constants for SplitMix64.
 * - A high-quality 64-bit mixing primitive (SplitMix64 finalizer).
 * - A simple combine primitive suitable for incremental hashing.
 *
 * Design notes:
 * - This is not cryptographic.
 * - The intent is determinism, good avalanche, and low overhead.
 */

#include <concepts>
#include <cstdint>
#include <ranges>

namespace treegen::hash {

// ------------------------------------------------------------
// Mixing and combining helpers
// ------------------------------------------------------------

// SplitMix64 constants (Steele et al.)
static constexpr std::size_t SplitMix64OffsetBasis = 1469598103934665603ULL;
static constexpr std::size_t SplitMix64Increment = 0x9e3779b97f4a7c15ULL;
static constexpr std::size_t SplitMix64Mul1 = 0xbf58476d1ce4e5b9ULL;
static constexpr std::size_t SplitMix64Mul2 = 0x94d049bb133111ebULL;

static constexpr std::size_t SplitMix64Shift1 = 30;
static constexpr std::size_t SplitMix64Shift2 = 27;
static constexpr std::size_t SplitMix64Shift3 = 31;

static constexpr std::size_t CombineShiftL = 6;
static constexpr std::size_t CombineShiftR = 2;

/**
 * @brief Mix a 64-bit value (SplitMix64 finalizer).
 *
 * @param hash Input value.
 * @return Mixed value with strong avalanche properties.
 */
[[nodiscard]] inline auto mix64(std::size_t hash) noexcept -> std::size_t {
    hash += SplitMix64Increment;
    hash = (hash ^ (hash >> SplitMix64Shift1)) * SplitMix64Mul1;
    hash = (hash ^ (hash >> SplitMix64Shift2)) * SplitMix64Mul2;
    return hash ^ (hash >> SplitMix64Shift3);
}

/**
 * @brief Combine a new value into an existing hash accumulator.
 *
 * This is intended for stable incremental hashing of small sequences.
 *
 * @param seed Hash accumulator to update.
 * @param value Value to combine.
 */
inline auto combine(std::size_t& seed, std::size_t value) noexcept -> void {
    // Mix value and fold into seed. The constant is the golden ratio for 64-bit.
    seed ^= mix64(value + SplitMix64Increment + (seed << CombineShiftL) + (seed >> CombineShiftR));
}

/**
 * @brief Hash function for any range of hashable elements.
 *
 * This requires that the element type is hashable.
 * We use std::hash<> for the element type, and Concepts to enforce that.
 *
 * @tparam Container
 */
template <std::ranges::range Container>
    requires std::default_initializable<
        std::hash<std::decay_t<std::ranges::range_value_t<Container>>>>
struct ContainerHash {
    [[nodiscard]] auto operator()(const Container& data) const noexcept -> std::size_t {
        std::size_t hash = SplitMix64OffsetBasis;
        using ElementT = std::decay_t<std::ranges::range_value_t<Container>>;

        for (const auto& element : data) {
            std::size_t element_hash = std::hash<ElementT>{}(element);
            hash ^= element_hash + SplitMix64Increment + (hash << CombineShiftL) +
                    (hash >> CombineShiftR);
        }
        return hash;
    }
};

} // namespace treegen::hash
