#include "channel.h"

#include <algorithm>

namespace channel
{
    Session::Session()
        : m_rng(static_cast<unsigned>(std::random_device{}()) ^
                static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count()))
    {
    }

    bool Session::roll(int percent)
    {
        if (percent <= 0)
            return false;
        if (percent >= 100)
            return true;
        return std::uniform_int_distribution<int>(0, 99)(m_rng) < percent;
    }

    int Session::randomInt(int min, int max)
    {
        if (max <= min)
            return min;
        return std::uniform_int_distribution<int>(min, max)(m_rng);
    }

    void Session::waitFor(int ms)
    {
        m_wake = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    }

    void Session::finish()
    {
        m_running = false;
        m_phase = Phase::Finished;
    }

    void Session::start(std::vector<uint8_t> frame, const Config &config)
    {
        m_frame = std::move(frame);
        m_config = config;
        m_config.chunkBytes = std::max(1, m_config.chunkBytes);
        m_result = Result{};
        m_sent = 0;
        m_running = true;

        if (m_frame.empty())
        {
            finish();
            return;
        }

        // Без эмуляции моноканала кадр просто уходит в порт.
        if (!m_config.enabled)
        {
            m_phase = Phase::Send;
            return;
        }

        m_phase = Phase::Listen;
    }

    bool Session::tick()
    {
        if (!m_running)
            return false;

        const auto now = std::chrono::steady_clock::now();

        switch (m_phase)
        {
        case Phase::Listen:
            if (roll(m_config.busyPercent))
            {
                waitFor(m_config.busyWaitMs);
                m_phase = Phase::WaitBusy;
                return true;
            }

            ++m_result.attempts;
            m_sent = 0;
            m_phase = Phase::Send;
            return true;

        case Phase::WaitBusy:
            if (now < m_wake)
                return true;
            m_phase = Phase::Listen;
            return true;

        case Phase::Send:
        {
            const int total = static_cast<int>(m_frame.size());
            const int end = std::min(m_sent + m_config.chunkBytes, total);
            const int chunk = end - m_sent;
            if (chunk <= 0)
            {
                finish();
                return false;
            }

            // Коллизия вычисляется для каждого байта, но передачу не прерывает:
            // повреждённый байт отмечается в интерфейсе, кадр уходит целиком.
            if (m_config.enabled)
            {
                for (int i = m_sent; i < end; ++i)
                {
                    if (roll(m_config.collisionPercent))
                    {
                        ++m_result.collisions;
                        if (m_onCollision)
                            m_onCollision(i, m_result.attempts);
                    }
                }
            }

            if (!m_send || !m_send(m_frame.data() + m_sent, static_cast<size_t>(chunk)))
            {
                finish();
                return false;
            }

            m_sent += chunk;

            if (m_sent >= total)
            {
                finish();
                return false;
            }
            return true;
        }

        case Phase::WaitBackoff:
            if (now < m_wake)
                return true;
            m_phase = Phase::Listen;
            return true;

        case Phase::Finished:
            return false;
        }

        return false;
    }

    void Session::cancel()
    {
        if (!m_running)
            return;
        finish();
    }
}
