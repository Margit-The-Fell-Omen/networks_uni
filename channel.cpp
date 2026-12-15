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

    void Session::scheduleRetry()
    {
        if (m_result.collisions >= m_config.maxAttempts)
        {
            finish();
            return;
        }

        // Стандартная двоичная экспоненциальная пауза:
        // после n-й коллизии k = random(0 .. 2^n - 1), задержка k * слот.
        const int n = std::min(m_result.collisions, 10);
        const int maxK = (1 << n) - 1;
        const int k = randomInt(0, maxK);
        waitFor(k * m_config.slotTimeMs);
        m_phase = Phase::WaitBackoff;
    }

    void Session::start(std::vector<uint8_t> frame, const Config &config)
    {
        m_frame = std::move(frame);
        m_config = config;
        m_config.chunkBytes = std::max(1, m_config.chunkBytes);
        m_result = Result{};
        m_sent = 0;
        m_collision = false;
        m_collisionAt = 0;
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
            m_collision = false;
            m_collisionAt = 0;
            // Коллизия разыгрывается на попытку передачи кадра, а затем
            // привязывается к конкретному байту (вариант 1: коллизия
            // рассматривается в отношении отдельного байта).
            if (roll(m_config.collisionPercent) && !m_frame.empty())
            {
                m_collision = true;
                m_collisionAt = randomInt(0, static_cast<int>(m_frame.size()) - 1);
            }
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
            int end = std::min(m_sent + m_config.chunkBytes, total);
            if (end <= m_sent)
            {
                finish();
                return false;
            }

            // Коллизия происходит на выбранном байте: отправляем часть
            // порции до него включительно и обрываем передачу.
            const bool hit = m_collision && m_collisionAt >= m_sent && m_collisionAt < end;
            if (hit)
                end = m_collisionAt + 1;

            const int chunk = end - m_sent;
            if (!m_send || !m_send(m_frame.data() + m_sent, static_cast<size_t>(chunk)))
            {
                finish();
                return false;
            }

            m_sent = end;

            if (hit)
            {
                ++m_result.collisions;
                if (m_onCollision)
                    m_onCollision(m_collisionAt, m_result.attempts);
                m_collision = false;
                m_phase = Phase::Jam;
                return true;
            }

            if (m_sent >= total)
            {
                finish();
                return false;
            }
            return true;
        }

        case Phase::Jam:
        {
            const int jamBytes = std::max(1, m_config.jamBytes);
            const std::vector<uint8_t> jam(static_cast<size_t>(jamBytes), m_config.jamValue);
            if (!m_send || !m_send(jam.data(), jam.size()))
            {
                finish();
                return false;
            }

            scheduleRetry();
            return m_running;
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
