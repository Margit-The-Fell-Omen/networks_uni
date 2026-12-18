#include "link_emu.h"

#include <utility>

namespace linkemu {

    void Emulator::push(std::vector<uint8_t> bytes, Tag tag) {
        if (bytes.empty())
            return;
        if (!config.enabled) {
            m_ready.push_back(std::move(bytes));
            return;
        }
        if (m_held.empty())
            m_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(HOLD_MS);
        m_held.push_back({std::move(bytes), tag});
    }

    bool Emulator::pop(std::vector<uint8_t> &out) {
        if (!m_held.empty() && std::chrono::steady_clock::now() >= m_until) {
            auto rnd = [&](int n) {
                return std::uniform_int_distribution<int>(0, n - 1)(m_rng);
            };
            if (rnd(100) < LOSS_PERCENT) {
                const int i = rnd(static_cast<int>(m_held.size()));
                Held lost = std::move(m_held[static_cast<size_t>(i)]);
                m_held.erase(m_held.begin() + i);
                if (onEvent)
                    onEvent(Event::Lost, lost.bytes.size());
                if (onTaggedEvent)
                    onTaggedEvent(Event::Lost, lost.bytes.size(), lost.tag);
            }
            const int n = static_cast<int>(m_held.size());
            if (n > 1 && rnd(100) < REORDER_PERCENT) {
                const int i = rnd(n);
                int j = rnd(n - 1);
                if (j >= i)
                    ++j;
                const size_t sizeI = m_held[static_cast<size_t>(i)].bytes.size();
                const size_t sizeJ = m_held[static_cast<size_t>(j)].bytes.size();
                const Tag tagI = m_held[static_cast<size_t>(i)].tag;
                const Tag tagJ = m_held[static_cast<size_t>(j)].tag;
                std::swap(m_held[static_cast<size_t>(i)], m_held[static_cast<size_t>(j)]);
                if (onEvent)
                    onEvent(Event::Swapped, sizeI);
                if (onTaggedEvent) {
                    onTaggedEvent(Event::Swapped, sizeI, tagI);
                    onTaggedEvent(Event::Swapped, sizeJ, tagJ);
                }
            }
            for (auto &h : m_held)
                m_ready.push_back(std::move(h.bytes));
            m_held.clear();
        }
        if (m_ready.empty())
            return false;
        out = std::move(m_ready.front());
        m_ready.erase(m_ready.begin());
        return true;
    }

    void Emulator::clear() {
        m_held.clear();
        m_ready.clear();
    }
}
