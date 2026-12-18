#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <vector>

namespace linkemu {

    using Tag = uint64_t;

    constexpr int LOSS_PERCENT    = 10;
    constexpr int REORDER_PERCENT = 40;
    constexpr int HOLD_MS         = 30;

    enum class Event { Lost, Swapped };

    class Emulator
    {
    public:
        struct Config { bool enabled = false; } config;

        std::function<void(Event, size_t)> onEvent;
        std::function<void(Event, size_t, Tag)> onTaggedEvent;

        void push(std::vector<uint8_t> bytes, Tag tag = 0);
        bool pop(std::vector<uint8_t> &out);
        void clear();

    private:
        struct Held {
            std::vector<uint8_t> bytes;
            Tag tag = 0;
        };

        std::mt19937 m_rng{ static_cast<unsigned>(std::random_device{}()) };
        std::vector<Held> m_held;
        std::vector<std::vector<uint8_t>> m_ready;
        std::chrono::steady_clock::time_point m_until{};
    };
}
