#include "link_emu.h"

#include <utility>

namespace linkemu {

    void Emulator::push(std::vector<uint8_t> bytes) {
        if (!config.enabled) {
            m_ready.push_back(std::move(bytes));
            return;
        }
        if (m_held.empty())
            m_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(HOLD_MS);
        m_held.push_back(std::move(bytes));
    }

    bool Emulator::pop(std::vector<uint8_t> &out) {
        if (!m_held.empty() && std::chrono::steady_clock::now() >= m_until) {
            auto rnd = [&](int n) {
                return std::uniform_int_distribution<int>(0, n - 1)(m_rng);
            };
            if (rnd(100) < LOSS_PERCENT)
                m_held.erase(m_held.begin() + rnd(static_cast<int>(m_held.size())));
            const int n = static_cast<int>(m_held.size());
            if (n > 1 && rnd(100) < REORDER_PERCENT) {
                const int i = rnd(n);
                const int j = rnd(n - 1);
                std::swap(m_held[i], m_held[j + (j >= i)]);
            }
            for (auto &b : m_held)
                m_ready.push_back(std::move(b));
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
