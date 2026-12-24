#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

namespace hashing {
/// @brief Mixes hash bits as in
/// https://stackoverflow.com/questions/45218741/how-to-create-a-custom-murmur-avalanche-mixer
#include <cstddef>
inline std::size_t murmurAvalancheMixer(std::size_t h) noexcept
{
    static_assert(sizeof(std::size_t) == 4u || sizeof(std::size_t) == 8u,
                  "Not implemented bitness.");

    if constexpr (sizeof(std::size_t) == 8u)
    { // 64-bit
        h ^= h >> 33u;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33u;
        h *= 0xc4ceb9fe1a85ec53ULL;
        h ^= h >> 33u;
    }
    else
    { // 32-bit
        h ^= h >> 16u;
        h *= 0x85ebca6bu;
        h ^= h >> 13u;
        h *= 0xc2b2ae35u;
        h ^= h >> 16u;
    }
    return h;
}

/// @brief Scrambles a single value using Murmur3 constants.
inline std::size_t murmurScramble(std::size_t k) noexcept
{
    static_assert(sizeof(std::size_t) == 4u || sizeof(std::size_t) == 8u,
                  "Not implemented bitness.");

    if constexpr (sizeof(std::size_t) == 8u)
    {
        k *= 0x87c37b91114253d5ULL;
        k = (k << 31u) | (k >> (64u - 31u));
        k *= 0x4cf5ad432745937fULL;
    }
    else
    {
        k *= 0xcc9e2d51u;
        k = (k << 15u) | (k >> 17u);
        k *= 0x1b873593u;
    }
    return k;
}

/// @brief Combines current hash seed with a new scrambled value.
inline void murmurCombine(std::size_t &seed, std::size_t scrambled_v) noexcept
{
    static_assert(sizeof(std::size_t) == 4u || sizeof(std::size_t) == 8u,
                  "Not implemented bitness.");

    seed ^= scrambled_v;
    if constexpr (sizeof(std::size_t) == 8u)
    {
        seed = (seed << 27u) | (seed >> (64u - 27u));
        seed = seed * 5u + 0x52dce729u;
    }
    else
    {
        seed = (seed << 13u) | (seed >> 19u);
        seed = seed * 5u + 0xe6546b64u;
    }
    seed = murmurAvalancheMixer(seed);
}

/// @brief Helper to hash multi-field classes using Murmur algorithms.
/// https://en.wikipedia.org/wiki/MurmurHash#cite_note-Horvath-7
class MurmurHasher
{
  public:
    ~MurmurHasher() = default;
    MurmurHasher(MurmurHasher &&) = delete;
    MurmurHasher &operator=(MurmurHasher &&) = delete;
    MurmurHasher(const MurmurHasher &) = delete;
    MurmurHasher &operator=(const MurmurHasher &) = delete;

    MurmurHasher() :
        MurmurHasher(0u)
    {
    }

    explicit MurmurHasher(std::size_t seed) :
        seed_(seed),
        bytes_count_(0u)
    {
    }

    /// @brief Adds field to hash.
    /// @param value Field to hash, it must be hashable via @p hasher.
    /// @param hasher = hasher to hash @p value.
    template <typename taValue, typename taHasher = std::hash<taValue>>
    void addField(const taValue &value, taHasher hasher = taHasher{}) noexcept
    {
        bytes_count_ += getBytesSize(value);
        hashing::murmurCombine(seed_, hashing::murmurScramble(hasher(value)));
    }

    /// @brief Computes final hash for fields added via addField().
    [[nodiscard]]
    std::size_t finalize() const noexcept
    {
        auto seed = seed_;
        seed ^= static_cast<decltype(seed)>(bytes_count_);
        return hashing::murmurAvalancheMixer(seed);
    }

  private:
    template <typename taValue>
    static constexpr std::size_t getBytesSize(const taValue &value) noexcept
    {
        if constexpr (requires { value.size(); })
        {
            return value.size() * sizeof(typename taValue::value_type);
        }
        return sizeof(taValue);
    }

    std::size_t seed_;
    std::uint32_t bytes_count_;
};
} // namespace hashing
