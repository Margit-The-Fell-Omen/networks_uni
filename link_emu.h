#pragma once

#include <chrono>
#include <cstdint>
#include <random>
#include <vector>

namespace linkemu {

    constexpr int LOSS_PERCENT = 10;
    constexpr int REORDER_PERCENT = 40;
    constexpr int HOLD_MS = 30;

    class Emulator {
    public:
        struct Config { bool enabled = false; } config;

        void push(std::vector<uint8_t> bytes);
        bool pop(std::vector<uint8_t> &out);
        void clear() { m_held.clear(); m_ready.clear(); }

    private:
        std::mt19937 m_rng{ static_cast<unsigned>(std::random_device{}()) };
        std::vector<std::vector<uint8_t>> m_held, m_ready;
        std::chrono::steady_clock::time_point m_until{};
    };
}
