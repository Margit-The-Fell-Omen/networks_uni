#include "link_emu.h"

#include <utility>

namespace linkemu
{
    Emulator::Emulator()
        : m_rng(static_cast<unsigned>(std::random_device{}()) ^
                static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count()))
    {
    }

    bool Emulator::roll(int percent)
    {
        return percent > 0 && std::uniform_int_distribution<int>(0, 99)(m_rng) < percent;
    }

    int Emulator::randomInt(int min, int max)
    {
        if (max <= min)
            return min;
        return std::uniform_int_distribution<int>(min, max)(m_rng);
    }

    void Emulator::push(std::vector<uint8_t> bytes)
    {
        if (bytes.empty())
            return;
        if (!config.enabled)
            m_ready.push_back(std::move(bytes));
        else
            m_held.push_back({std::move(bytes), std::chrono::steady_clock::now()});
    }

    bool Emulator::pop(std::vector<uint8_t> &out)
    {
        if (!m_held.empty())
        {
            if (!config.enabled)
            {
                for (auto &h : m_held)
                    m_ready.push_back(std::move(h.bytes));
                m_held.clear();
            }
            else if (std::chrono::steady_clock::now() - m_held.front().at >=
                     std::chrono::milliseconds(config.holdMs))
            {
                release();
            }
        }

        if (m_ready.empty())
            return false;
        out = std::move(m_ready.front());
        m_ready.pop_front();
        return true;
    }

    void Emulator::release()
    {
        if (roll(config.lossPercent))
        {
            const int i = randomInt(0, static_cast<int>(m_held.size()) - 1);
            m_held.erase(m_held.begin() + i);
        }

        if (m_held.size() >= 2 && roll(config.reorderPercent))
        {
            const int n = static_cast<int>(m_held.size());
            const int i = randomInt(0, n - 1);
            int j = randomInt(0, n - 2);
            if (j >= i)
                ++j;
            std::swap(m_held[static_cast<size_t>(i)], m_held[static_cast<size_t>(j)]);
        }

        for (auto &h : m_held)
            m_ready.push_back(std::move(h.bytes));
        m_held.clear();
    }

    void Emulator::clear()
    {
        m_held.clear();
        m_ready.clear();
    }
}
