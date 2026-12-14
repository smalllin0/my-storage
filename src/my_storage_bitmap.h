#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <sdkconfig.h>

/// @brief 记录索引（负值表示无效）
using BitmapIndex = int32_t;

/// @brief 记录占用位图：按 32 位一组，可表示超过 32 条记录
/// @note word 数 = ceil(CONFIG_MAX_STORAGE / 32)，每个 word 单独占用一个 NVS key。
///       序列化和持久化由 StorageManager 负责，本结构只负责位运算与遍历。
struct Bitmap {
    static constexpr size_t kBitsPerWord = 32;
    static constexpr size_t kWordCount =
        (static_cast<size_t>(CONFIG_MAX_STORAGE) + kBitsPerWord - 1) / kBitsPerWord;

    std::array<uint32_t, kWordCount> words{};

    /// @brief 某个 word 中处于有效记录范围内的位掩码（最后一个 word 的高位可能为 0）
    static constexpr uint32_t ValidMask(size_t w) {
        if (w + 1 < kWordCount) return ~uint32_t(0);
        constexpr size_t rem = static_cast<size_t>(CONFIG_MAX_STORAGE) % kBitsPerWord;
        return rem == 0 ? ~uint32_t(0) : ((uint32_t(1) << rem) - 1);
    }

    bool Test(BitmapIndex i) const {
        if (i < 0 || i >= static_cast<BitmapIndex>(CONFIG_MAX_STORAGE)) return false;
        const size_t u = static_cast<size_t>(i);
        return (words[u / kBitsPerWord] & (uint32_t(1) << (u % kBitsPerWord))) != 0;
    }

    void Set(BitmapIndex i) {
        if (i < 0 || i >= static_cast<BitmapIndex>(CONFIG_MAX_STORAGE)) return;
        const size_t u = static_cast<size_t>(i);
        words[u / kBitsPerWord] |= (uint32_t(1) << (u % kBitsPerWord));
    }

    void Reset(BitmapIndex i) {
        if (i < 0 || i >= static_cast<BitmapIndex>(CONFIG_MAX_STORAGE)) return;
        const size_t u = static_cast<size_t>(i);
        words[u / kBitsPerWord] &= ~(uint32_t(1) << (u % kBitsPerWord));
    }

    bool Any() const {
        for (size_t w = 0; w < kWordCount; ++w) {
            if (words[w] & ValidMask(w)) return true;
        }
        return false;
    }

    bool Full() const {
        for (size_t w = 0; w < kWordCount; ++w) {
            if ((words[w] & ValidMask(w)) != ValidMask(w)) return false;
        }
        return true;
    }

    size_t Count() const {
        size_t n = 0;
        for (size_t w = 0; w < kWordCount; ++w) {
            n += static_cast<size_t>(std::popcount(words[w] & ValidMask(w)));
        }
        return n;
    }

    /// @brief 第一个已占用索引；无则返回 CONFIG_MAX_STORAGE
    BitmapIndex FirstSet() const {
        for (size_t w = 0; w < kWordCount; ++w) {
            const auto v = words[w] & ValidMask(w);
            if (v) return static_cast<BitmapIndex>(w * kBitsPerWord + std::countr_zero(v));
        }
        return CONFIG_MAX_STORAGE;
    }

    /// @brief 第一个空闲索引；已满则返回 CONFIG_MAX_STORAGE
    BitmapIndex FirstClear() const {
        for (size_t w = 0; w < kWordCount; ++w) {
            const auto v = (~words[w]) & ValidMask(w);
            if (v) return static_cast<BitmapIndex>(w * kBitsPerWord + std::countr_zero(v));
        }
        return CONFIG_MAX_STORAGE;
    }

    /// @brief 最高已占用索引 + 1；无记录时返回 0
    BitmapIndex End() const {
        for (size_t w = kWordCount; w > 0; --w) {
            const auto v = words[w - 1] & ValidMask(w - 1);
            if (v) {
                return static_cast<BitmapIndex>((w - 1) * kBitsPerWord + kBitsPerWord -
                                                std::countl_zero(v));
            }
        }
        return 0;
    }

    /// @brief i 之后的下一个已占用索引；无则返回 CONFIG_MAX_STORAGE
    BitmapIndex NextSet(BitmapIndex i) const {
        for (auto index = i + 1; index < static_cast<BitmapIndex>(CONFIG_MAX_STORAGE); ++index) {
            if (Test(index)) return index;
        }
        return CONFIG_MAX_STORAGE;
    }

    /// @brief 构造只有第 i 位置 1 的掩码（供 MyStorage 收集待删位使用）
    static Bitmap Single(BitmapIndex i) {
        Bitmap b{};
        if (i >= 0 && i < static_cast<BitmapIndex>(CONFIG_MAX_STORAGE)) b.Set(i);
        return b;
    }

    Bitmap& operator|=(const Bitmap& o) {
        for (size_t w = 0; w < kWordCount; ++w) words[w] |= o.words[w];
        return *this;
    }
    Bitmap& operator&=(const Bitmap& o) {
        for (size_t w = 0; w < kWordCount; ++w) words[w] &= o.words[w];
        return *this;
    }
    Bitmap operator&(const Bitmap& o) const {
        Bitmap r = *this;
        r &= o;
        return r;
    }
    Bitmap& operator-=(const Bitmap& o) {
        for (size_t w = 0; w < kWordCount; ++w) words[w] &= ~o.words[w];
        return *this;
    }
    Bitmap operator-(const Bitmap& o) const {
        Bitmap r = *this;
        r -= o;
        return r;
    }
};
