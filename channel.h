#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <vector>

namespace channel
{
    // Вариант 1: занятость канала 10 %, коллизия 40 %,
    // коллизия рассматривается в отношении отдельного байта,
    // дополнение к алгоритму - jam-сигнал.
    constexpr int BUSY_PERCENT      = 10;
    constexpr int COLLISION_PERCENT = 40;
    constexpr int MAX_ATTEMPTS      = 16;
    constexpr int BUSY_WAIT_MS      = 10;
    constexpr int SLOT_TIME_MS      = 50;
    constexpr int JAM_BYTES         = 1;
    constexpr uint8_t JAM_VALUE     = 0x10;
    constexpr int CHUNK_BYTES       = 8;

    struct Config
    {
        bool enabled = true;
        int busyPercent = BUSY_PERCENT;
        int collisionPercent = COLLISION_PERCENT;
        int maxAttempts = MAX_ATTEMPTS;
        int busyWaitMs = BUSY_WAIT_MS;
        int slotTimeMs = SLOT_TIME_MS;
        int jamBytes = JAM_BYTES;
        uint8_t jamValue = JAM_VALUE;
        int chunkBytes = CHUNK_BYTES;
    };

    struct Result
    {
        int collisions = 0;
        int attempts = 0;
    };

    // Пошаговая реализация CSMA/CD. Один tick() выполняет один шаг:
    // прослушивание, передачу порции байт, jam-сигнал или задержку.
    // Отдельный поток передаче не нужен, поэтому интерфейс остаётся отзывчивым.
    class Session
    {
    public:
        using SendFn = std::function<bool(const uint8_t *data, size_t size)>;
        using CollisionFn = std::function<void(int byteIndex, int attempt)>;

        Session();

        void setSend(SendFn fn) { m_send = std::move(fn); }
        void setOnCollision(CollisionFn fn) { m_onCollision = std::move(fn); }

        void start(std::vector<uint8_t> frame, const Config &config);
        bool tick();
        void cancel();

        bool running() const { return m_running; }

    private:
        enum class Phase { Idle, Listen, WaitBusy, Send, Jam, WaitBackoff, Finished };

        bool roll(int percent);
        int randomInt(int min, int max);
        void waitFor(int ms);
        void finish();
        void scheduleRetry();

        std::vector<uint8_t> m_frame;
        Config m_config;
        Result m_result;
        Phase m_phase = Phase::Idle;
        bool m_running = false;

        int m_sent = 0;
        bool m_collision = false;
        int m_collisionAt = 0;
        std::chrono::steady_clock::time_point m_wake;

        std::mt19937 m_rng;

        SendFn m_send;
        CollisionFn m_onCollision;
    };
}
