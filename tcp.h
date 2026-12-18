#pragma once
#include <array>
#include <cstdint>
#include <cstddef>
#include <chrono>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace tcp
{
    constexpr uint8_t SYN = 1 << 0;     // связь вообще начинается
    constexpr uint8_t ACK = 1 << 1;     // подтверждение от приёмника
    constexpr uint8_t FIN = 1 << 2;     // передача закончена -> закрываем сторону соединения

    constexpr size_t MSS              = 77;   // = frame::MAX_DATA_LEN
    // 255, а не 256: при 8-битном SN полный буфер в 256 байт замыкает
    // следующий SN на стартовый, и подтверждение всего буфера неотличимо
    // от дублирующего ACK.
    constexpr size_t TCP_BUFFER_SIZE  = 255;  // фиксированный размер буферов TCP
    constexpr int    RTO_MS           = 120000; // увеличенный таймаут повтора (120 с)
    constexpr int    MAX_RETRIES      = 10;   // повторов одного сегмента до обрыва соединения
    constexpr int    DUP_ACK_LIMIT    = 3;    // порог Fast Retransmit
    constexpr int    ACK_DELAY_MS     = 50;   // задержка ACK, если нечего отправить с данными
    // Таймауты закрытия не привязываем к огромному RTO, иначе после
    // закрытия соединение зависает в TIME_WAIT/ожидании на минуты.
    constexpr int    FIN_WAIT2_MS     = 2000;
    constexpr int    TIME_WAIT_MS     = 1000;

    static_assert(TCP_BUFFER_SIZE >= MSS, "TCP buffer must hold at least one segment");

    struct Segment
    {
        uint8_t sn = 0, an = 0, flags = 0;
        std::vector<uint8_t> data;
    };

    enum class State { Closed, Listen, SynSent, SynRcvd, Established,
                       FinWait1, FinWait2, CloseWait, LastAck, TimeWait };

    const wchar_t *stateName(State s);

    class Connection
    {
    public:
        Connection();

        void listen();                              // пассивное открытие
        void connect();                             // активное открытие
        bool send(const uint8_t *p, size_t n);      // в буфер передачи, false если не помещается
        void close();                               // отложенный FIN (после опустошения буфера)
        void abort();                               // сброс без FIN (выключение TCP/закрытие порта)
        void onSegment(const Segment &s);           // разобранный входящий кадр
        void onLinkLoss();                          // кадр потерян: запустить RTO
        void tick();                                // таймеры; вызывать часто
        void setReorder(bool enabled) { m_reorder = enabled; } // перемешивать порядок сегментов

        std::function<void(const Segment &)>          onOutgoing;  // формирование кадра
        std::function<void(const uint8_t *, size_t)>  onDeliver;   // данные по порядку -> окно вывода
        std::function<void(State)>                    onState;
        std::function<void()>                         onError;     // аварийный обрыв / сброс соединения
        std::function<void(const Segment &, bool tx)> onLog;       // каждый сегмент (tx=true - отправлен)

        State state() const { return m_state; }
        bool initiated() const { return m_initiated; } // активное открытие (connect)

        // Все данные буфера отправлены и подтверждены.
        bool txIdle() const { return m_txCount == 0 && !m_inFlight && !m_txActive; }
        // Все данные буфера уже отправлены (можно класть следующую порцию).
        bool txSent() const { return m_txCount == 0 && m_txPlan.empty(); }
        size_t txFree() const { return TCP_BUFFER_SIZE - m_txCount; }

    private:
        void reset();
        void setState(State s);
        void transmit(const Segment &s);            // лог + onOutgoing
        void emitTracked(Segment s);                // занимает номера: запомнить, запустить таймер
        void sendAck();                             // ответный ACK-сегмент (подтверждение)
        void retransmit();
        void armTimer();
        void pump();                                // отправить следующее (данные или FIN)
        void handleAck(const Segment &s);
        void handleDupAck(const Segment &s);
        void trimAcked(uint8_t oldUna, uint8_t ackedBytes);
        void finishAck();
        void handleData(const Segment &s);
        void onAllAcked();
        void enterTimeWait();
        void enterFinWait2();
        void fail();                                // аварийно закрыть соединение
        void acceptSyn(const Segment &s);           // пассивно принять SYN (Listen / перезапуск)

        State m_state = State::Closed;
        uint8_t m_sndUna = 0;   // самый старый неподтверждённый
        uint8_t m_sndNxt = 0;   // следующий к отправке
        uint8_t m_rcvNxt = 0;   // следующий ожидаемый
        uint8_t m_peerIsn = 0;  // ISN последнего принятого SYN

        struct TxRange
        {
            size_t offset = 0;
            size_t length = 0;
        };

        std::array<uint8_t, TCP_BUFFER_SIZE> m_txBuf{}; // линейный буфер текущего куска
        size_t m_txCount = 0;               // ещё не отправлено байт
        size_t m_txChunkLen = 0;
        uint8_t m_txBaseSN = 0;
        bool m_txActive = false;
        bool m_reorder = false;
        std::vector<TxRange> m_txPlan;      // очередь сегментов (перемешанная)

        std::array<uint8_t, TCP_BUFFER_SIZE> m_rxBuf{}; // буфер приёма
        size_t m_rxCount = 0;
        std::array<uint64_t, 4> m_rxSeen{}; // какие SN уже приняты/буферизованы

        bool    m_inFlight = false;
        std::vector<Segment> m_unacked;    // отправленные, но не подтверждённые сегменты
        std::vector<Segment> m_ooo;        // принятые не по порядку (ожидание пропуска)
        std::chrono::steady_clock::time_point m_deadline;
        std::chrono::steady_clock::time_point m_twDeadline;
        std::chrono::steady_clock::time_point m_finWait2Deadline;
        std::chrono::steady_clock::time_point m_ackDeadline;
        bool m_ackPending = false;         // отложенный ACK, если нет данных для пиггибэка
        int  m_retries = 0;
        int  m_dupAcks = 0;
        bool m_closeRequested = false;
        bool m_finSent = false;
        bool m_peerFinReceived = false;
        bool m_peerDataReceived = false;   // получены data/FIN от пира
        bool m_initiated = false;          // соединение открыто через connect()
        bool m_fastRetransmitted = false;  // повтор уже сделан по 3 dup ACK
        bool m_gapAckSent = false;         // 3 dup ACK для текущего пропуска уже отправлены

        std::mt19937 m_rng;
    };

    // "SN=10100010,AN=00101000,SYN=0,ACK=1,FIN=0"
    // Значения в том же битовом виде, что и поля кадра.
    std::wstring format(const Segment &s);
}
