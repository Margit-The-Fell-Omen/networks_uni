#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <random>
#include <vector>

namespace linkemu {

    using Tag = uint64_t;               // метка кадра, чтобы UI мог найти его в логе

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

    enum class Event { Lost, Swapped };

    class Emulator
    {
    public:
        Emulator();

        Config config;

        std::function<void(Event, size_t size)> onEvent;
        std::function<void(Event, size_t size, Tag tag)> onTaggedEvent;

        // Кадр, готовый к отправке (из цепочки TCP).
        void push(std::vector<uint8_t> frameBytes, Tag tag = 0);

        bool pop(std::vector<uint8_t> &out);

        bool pending() const { return !m_held.empty() || !m_ready.empty(); }

        void clear();

    private:
        struct Held
        {
            std::vector<uint8_t> bytes;
            std::chrono::steady_clock::time_point at;
            Tag tag = 0;
        };

        void release();                 // применить потерю/перестановку к партии
        bool roll(int percent);
        int randomInt(int min, int max);

        std::deque<Held> m_held;                    // накапливаются в окне
        std::deque<std::vector<uint8_t>> m_ready;   // можно отправлять
        std::mt19937 m_rng;
    };
}