#pragma once

// The most recent samples of one figure, for the Performance tab's graphs.

#include <algorithm>
#include <array>
#include <cstdint>

namespace wp {

class History {
public:
    static constexpr int kCapacity = 61; // 60 intervals

    void push(float value)
    {
        values_[static_cast<size_t>(head_)] = value;
        head_ = (head_ + 1) % kCapacity;
        size_ = std::min(size_ + 1, kCapacity);
        ++pushed_;
    }

    int size() const { return size_; }
    // 0: the oldest kept sample.
    float at(int i) const { return values_[static_cast<size_t>((head_ - size_ + i + kCapacity) % kCapacity)]; }
    float last() const { return size_ ? at(size_ - 1) : 0.0f; }
    float max() const
    {
        float m = 0;
        for (int i = 0; i < size_; ++i)
            m = std::max(m, at(i));
        return m;
    }
    uint64_t pushed() const { return pushed_; } // ever: moves the graph's grid along

private:
    std::array<float, kCapacity> values_{};
    int head_ = 0;
    int size_ = 0;
    uint64_t pushed_ = 0;
};

} // namespace wp
