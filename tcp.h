#pragma once
#include <cstdint>
#include <cstddef>
#include <chrono>
#include <deque>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace tcp
{
    constexpr uint8_t SYN = 1 << 0;     // связь вообще начинается
    constexpr uint8_t ACK = 1 << 1;     // подтверждение от приёмника
    constexpr uint8_t FIN = 1 << 2;     // передача закончена -> закрываем сторону соединения

    constexpr size_t MSS           = 77;   // = frame::MAX_DATA_LEN, но tcp от frame не зависит
    constexpr int    RTO_MS        = 500;  // фиксированный таймаут повтора
    constexpr int    MAX_RETRIES   = 10;   // повторов одного сегмента до обрыва соединения
    constexpr int    DUP_ACK_LIMIT = 3;    // порог Fast Retransmit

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
        void send(const uint8_t *p, size_t n);      // в буфер передачи
        void close();                               // отложенный FIN (после опустошения буфера)
        void abort();                               // сброс без FIN (выключение TCP/закрытие порта)
        void onSegment(const Segment &s);           // разобранный входящий кадр
        void tick();                                // таймеры; вызывать часто

        std::function<void(const Segment &)>          onOutgoing;  // формирование кадра
        std::function<void(const uint8_t *, size_t)>  onDeliver;   // данные по порядку -> окно вывода
        std::function<void(State)>                    onState;
        std::function<void(const Segment &, bool tx)> onLog;       // каждый сегмент (tx=true - отправлен)

        State state() const { return m_state; }


    private:
        void reset();
        void setState(State s);
        void transmit(const Segment &s);            // лог + onOutgoing
        void emitTracked(Segment s);                // занимает номера: запомнить, запустить таймер
        void sendAck();                             // чистый ACK, номера не занимает
        void retransmit();
        void armTimer();
        void pump();                                // отправить следующее (данные или FIN)
        void handleAck(const Segment &s);
        void handleData(const Segment &s);
        void onAllAcked();
        void enterTimeWait();

        State m_state = State::Closed;
        uint8_t m_sndUna = 0;   // самый старый неподтверждённый
        uint8_t m_sndNxt = 0;   // следующий к отправке
        uint8_t m_rcvNxt = 0;   // следующий ожидаемый

        std::deque<uint8_t>  m_txBuf;      // буфер передачи
        std::vector<uint8_t> m_rxBuf;      // буфер приёма 
        bool    m_inFlight = false;
        Segment m_lastSent;                // для повтора
        std::chrono::steady_clock::time_point m_deadline;
        std::chrono::steady_clock::time_point m_twDeadline;
        int  m_retries = 0;
        int  m_dupAcks = 0;
        bool m_closeRequested = false;
        bool m_finSent = false;
        bool m_peerFinReceived = false;

        std::mt19937 m_rng;
    };

    // "SN=10100010,AN=00101000,SYN=0,ACK=1,FIN=0"
    // Значения в том же битовом виде, что и поля кадра.
    std::wstring format(const Segment &s);
}