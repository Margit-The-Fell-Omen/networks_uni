#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <random>
#include <vector>

namespace linkemu {

    constexpr int LOSS_PERCENT    = 10;
    constexpr int REORDER_PERCENT = 40;
    constexpr int HOLD_MS         = 30;

    struct Config
    {
        bool enabled = false;
        int lossPercent = LOSS_PERCENT;
        int reorderPercent = REORDER_PERCENT;
        int holdMs = HOLD_MS;
    };

    class Emulator
    {
    public:
        Emulator();

        Config config;

        void push(std::vector<uint8_t> bytes);
        bool pop(std::vector<uint8_t> &out);
        void clear();

    private:
        struct Held
        {
            std::vector<uint8_t> bytes;
            std::chrono::steady_clock::time_point at;
        };

        void release();
        bool roll(int percent);
        int randomInt(int min, int max);

        std::deque<Held> m_held;
        std::deque<std::vector<uint8_t>> m_ready;
        std::mt19937 m_rng;
    };
}
