//
// Created by Михаил on 02.12.2026.
//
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
        if (percent <= 0)
            return false;
        if (percent >= 100)
            return true;
        return std::uniform_int_distribution<int>(0, 99)(m_rng) < percent;
    }

    int Emulator::randomInt(int min, int max)
    {
        if (max <= min)
            return min;
        return std::uniform_int_distribution<int>(min, max)(m_rng);
    }

    void Emulator::push(std::vector<uint8_t> frameBytes, Tag tag)
    {
        if (frameBytes.empty())
            return;

        if (!config.enabled)
        {
            m_ready.push_back(std::move(frameBytes));
            return;
        }

        m_held.push_back({std::move(frameBytes), std::chrono::steady_clock::now(), tag});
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
        if (!m_held.empty() && roll(config.lossPercent))
        {
            const int i = randomInt(0, static_cast<int>(m_held.size()) - 1);
            Held lost = std::move(m_held[static_cast<size_t>(i)]);
            m_held.erase(m_held.begin() + i);
            if (onEvent)
                onEvent(Event::Lost, lost.bytes.size());
            if (onTaggedEvent)
                onTaggedEvent(Event::Lost, lost.bytes.size(), lost.tag);
        }

        if (m_held.size() >= 2 && roll(config.reorderPercent))
        {
            const int n = static_cast<int>(m_held.size());
            const int i = randomInt(0, n - 1);
            int j = randomInt(0, n - 2);
            if (j >= i)
                ++j;                    // j != i
            const size_t size = m_held[static_cast<size_t>(i)].bytes.size();
            const size_t sizeJ = m_held[static_cast<size_t>(j)].bytes.size();
            const Tag tagI = m_held[static_cast<size_t>(i)].tag;
            const Tag tagJ = m_held[static_cast<size_t>(j)].tag;
            std::swap(m_held[static_cast<size_t>(i)], m_held[static_cast<size_t>(j)]);
            if (onEvent)
                onEvent(Event::Swapped, size);
            if (onTaggedEvent)
            {
                onTaggedEvent(Event::Swapped, size, tagI);
                onTaggedEvent(Event::Swapped, sizeJ, tagJ);
            }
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