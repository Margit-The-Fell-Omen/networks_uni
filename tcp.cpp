//
// Created by Михаил on 02.12.2026.
//

#include "tcp.h"

#include <algorithm>

namespace tcp {
    const wchar_t *stateName(State s) {
        switch (s){
            case State::Closed:      return L"CLOSED";
            case State::Listen:      return L"LISTEN";
            case State::SynSent:     return L"SYN_SENT";
            case State::SynRcvd:     return L"SYN_RCVD";
            case State::Established: return L"ESTABLISHED";
            case State::FinWait1:    return L"FIN_WAIT_1";
            case State::FinWait2:    return L"FIN_WAIT_2";
            case State::CloseWait:   return L"CLOSE_WAIT";
            case State::LastAck:     return L"LAST_ACK";
            case State::TimeWait:    return L"TIME_WAIT";
        }
        return L"";
    }

    Connection::Connection() :m_rng(static_cast<unsigned>(std::random_device{}()) ^
        static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count())) {
    }

    void Connection::setState(State s) {
        if (m_state == s)
            return;
        m_state = s;
        if (onState)
            onState(s);
    }

    void Connection::reset() {
        m_txHead = m_txTail = m_txCount = 0;
        m_rxCount = 0;
        m_inFlight = false;
        m_unacked.clear();
        m_ooo.clear();
        m_retries = 0;
        m_dupAcks = 0;
        m_closeRequested = false;
        m_finSent =false;
        m_peerFinReceived = false;
        m_peerDataReceived = false;

        const uint8_t isn = static_cast<uint8_t>(std::uniform_int_distribution<int>(0,255)(m_rng));
        m_sndUna = m_sndNxt = isn;
        m_rcvNxt = 0;
        m_peerIsn = 0;
    }

    void Connection::armTimer() {
        m_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(RTO_MS);
    }

    void Connection::transmit(const Segment &s) {
        if (onLog)
            onLog(s,true);
        if (onOutgoing)
            onOutgoing(s);
    }

    void Connection::emitTracked(Segment s) {
        m_unacked.push_back(s);
        m_inFlight = true;
        m_retries = 0;
        m_dupAcks = 0;
        // SN продвигается только данными: на число байт данных,
        // а у сегмента без данных — на 0.
        m_sndNxt = static_cast<uint8_t>(m_sndNxt + s.data.size());
        armTimer();
        transmit(s);
    }

    void Connection::sendAck() {
        Segment a;
        a.flags = ACK;
        a.sn = m_sndNxt;
        a.an = m_rcvNxt;
        transmit(a);
    }

    void Connection::retransmit() {
        // Fast Retransmit: повторяем самый старый неподтверждённый сегмент.
        if (!m_inFlight || m_unacked.empty())
            return;
        Segment s = m_unacked.front();
        if (s.flags & ACK)
            s.an = m_rcvNxt;
        armTimer();
        transmit(s);
    }

    void Connection::enterTimeWait() {
        m_twDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2 * RTO_MS);
        setState(State::TimeWait);
    }

    void Connection::enterFinWait2() {
        m_finWait2Deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(FIN_WAIT2_MS);
        setState(State::FinWait2);
    }

    void Connection::fail() {
        if (m_state == State::Closed)
            return;
        if (onError)
            onError();
        m_inFlight = false;
        m_unacked.clear();
        m_ooo.clear();
        setState(State::Closed);
    }

    void Connection::acceptSyn(const Segment &s) {
        m_peerIsn = s.sn;
        m_rcvNxt = s.sn;
        Segment r;
        r.flags = SYN | ACK;
        r.sn = m_sndNxt;
        r.an = m_rcvNxt;
        setState(State::SynRcvd);
        emitTracked(r);
    }

    void Connection::listen() {
        reset();
        setState(State::Listen);
    }

    void Connection::connect() {
        reset();
        setState(State::SynSent);

        Segment syn;
        syn.flags = SYN;
        syn.sn = m_sndNxt;
        emitTracked(syn);
    }

    bool Connection::send(const uint8_t *p, size_t n) {
        if (m_state != State::SynSent && m_state != State::SynRcvd &&
            m_state != State::Established && m_state != State::CloseWait)
            return false;
        if (m_closeRequested)
            return false;
        if (n > TCP_BUFFER_SIZE - m_txCount)
            return false;                       // фиксированный буфер переполнен

        for (size_t i = 0; i < n; ++i) {
            m_txBuf[m_txTail] = p[i];
            m_txTail = (m_txTail + 1) % TCP_BUFFER_SIZE;
            ++m_txCount;
        }

        pump();
        return true;
    }

    void Connection::close() {
        if (m_state == State::Closed || m_state == State::Listen) {
            m_inFlight = false;
            setState(State::Closed);
            return;
        }

        m_closeRequested = true;
        pump();
    }

    void Connection::abort() {
        reset();
        setState(State::Closed);
    }

    void Connection::pump() {
        if (m_state != State::Established && m_state != State::CloseWait)
            return;
        if (m_inFlight)
            return;                     // маятник: ждём сегмент от другой стороны

        if (m_txCount > 0) {
            const size_t n = std::min(MSS, m_txCount);
            Segment d;
            d.flags = ACK;
            d.sn = m_sndNxt;
            d.an = m_rcvNxt;
            d.data.resize(n);
            for (size_t i = 0; i < n; ++i) {
                d.data[i] = m_txBuf[m_txHead];
                m_txHead = (m_txHead + 1) % TCP_BUFFER_SIZE;
                --m_txCount;
            }
            emitTracked(d);
            return;                     // следующий сегмент — только после ответа пира
        }

        if (m_closeRequested && !m_finSent && m_peerDataReceived && m_unacked.empty()) {
            Segment f;
            f.flags = FIN | ACK;
            f.sn = m_sndNxt;
            f.an = m_rcvNxt;
            m_finSent = true;
            setState(m_state == State::Established ? State::FinWait1 : State::LastAck);
            emitTracked(f);
        }
    }

    void Connection::onSegment(const Segment &s) {
        if (onLog)
            onLog(s,false);
        switch (m_state) {
            case State::Closed:
                return;

            case State::Listen:
                if ((s.flags & SYN) && !(s.flags & ACK))
                    acceptSyn(s);
                return;

            case State::SynSent:
                if ((s.flags & SYN) && (s.flags & ACK) && s.an == m_sndNxt) {
                    m_sndUna = s.an;
                    m_inFlight = false;
                    m_unacked.clear();
                    m_peerIsn = s.sn;
                    m_rcvNxt = s.sn;
                    sendAck();                 // пустой ACK для SYN разрешён
                    setState(State::Established);
                    pump();
                    return;
                }
                if ((s.flags & SYN) && !(s.flags & ACK)) {
                    // Одновременное открытие: оба отправили SYN.
                    // SYN не расходует SN, поэтому SYN|ACK содержит тот же SN.
                    m_peerIsn = s.sn;
                    m_rcvNxt = s.sn;
                    Segment r;
                    r.flags = SYN | ACK;
                    r.sn = m_sndUna;
                    r.an = m_rcvNxt;
                    setState(State::SynRcvd);
                    emitTracked(r);
                }
                return;

            case State::SynRcvd:
                if ((s.flags & SYN) && !(s.flags & ACK)) {
                    if (s.sn == m_peerIsn) {
                        retransmit();       // дубликат того же SYN
                    } else {
                        // Пир перезапустил соединение с новым SYN
                        if (onError)
                            onError();
                        reset();
                        acceptSyn(s);
                    }
                    return;
                }
                break;

            default:
                if (s.flags & SYN) {
                    if (s.flags & ACK) {
                        sendAck();
                    } else {
                        // Новый SYN от перезапустившегося пира: сбрасываем
                        // старое соединение и принимаем как пассивное открытие.
                        if (onError)
                            onError();
                        reset();
                        acceptSyn(s);
                    }
                    return;
                }
                break;
        }

        if (s.flags & ACK)
            handleAck(s);

        if (m_state == State::Closed || m_state == State::Listen ||
            m_state == State::SynSent || m_state == State::SynRcvd)
            return;

        handleData(s);
        pump();
    }

    void Connection::handleAck(const Segment &s)
    {
        if (!m_inFlight)
            return;

        // Получен ответный сегмент от другой стороны.
        m_peerDataReceived = true;

        const uint8_t outstanding = static_cast<uint8_t>(m_sndNxt - m_sndUna);
        const uint8_t acked = static_cast<uint8_t>(s.an - m_sndUna);

        // SYN/SYN-ACK/FIN не занимают SN: их подтверждение приходит
        // с тем же an == m_sndNxt == m_sndUna.
        if (outstanding == 0)
        {
            if (s.an == m_sndNxt)
            {
                m_sndUna = m_sndNxt;
                m_dupAcks = 0;
                m_retries = 0;
                m_unacked.clear();
                m_inFlight = false;
                onAllAcked();
            }
            return;
        }

        if (acked > 0 && acked <= outstanding)
        {
            // Снимаем подтверждённые сегменты (ACK может быть накопленным).
            size_t consumed = 0;
            while (!m_unacked.empty() &&
                   consumed + m_unacked.front().data.size() <= acked)
            {
                consumed += m_unacked.front().data.size();
                m_unacked.erase(m_unacked.begin());
            }
            if (consumed < acked && !m_unacked.empty())
            {
                // Частичное подтверждение внутри сегмента.
                Segment &f = m_unacked.front();
                const size_t part = acked - consumed;
                if (part < f.data.size())
                {
                    f.data.erase(f.data.begin(),
                                 f.data.begin() + static_cast<std::ptrdiff_t>(part));
                    f.sn = static_cast<uint8_t>(f.sn + part);
                }
            }

            m_sndUna = s.an;
            m_dupAcks = 0;
            m_retries = 0;
            if (m_sndUna == m_sndNxt)
            {
                m_unacked.clear();
                m_inFlight = false;
                onAllAcked();
            }
            else
            {
                armTimer();
            }
        }
        else if (acked == 0 && !(s.flags & (SYN | FIN)))
        {
            // Дублирующий ACK может прийти и в data-сегменте другой стороны
            // (пустые ACK для data не отправляются).
            if (++m_dupAcks >= DUP_ACK_LIMIT)
            {
                m_dupAcks = 0;
                if (++m_retries > MAX_RETRIES)
                    fail();
                else
                    retransmit();
            }
        }
    }

    void Connection::onAllAcked()
    {
        switch (m_state)
        {
        case State::SynRcvd:
            setState(State::Established);
            break;
        case State::FinWait1:
            if (m_peerFinReceived)
                enterTimeWait();
            else
                enterFinWait2();
            break;
        case State::LastAck:
            setState(State::Closed);
            break;
        default:
            break;
        }
    }

    void Connection::handleData(const Segment &s)
    {
        const bool hasFin = (s.flags & FIN) != 0;
        if (s.data.empty() && !hasFin)
            return;

        auto deliver = [&](const std::vector<uint8_t> &data)
        {
            if (data.empty())
                return;
            if (data.size() > TCP_BUFFER_SIZE - m_rxCount)
                return;
            for (uint8_t byte : data)
                m_rxBuf[m_rxCount++] = byte;

            // SN продвигается на число байт данных.
            m_rcvNxt = static_cast<uint8_t>(m_rcvNxt + data.size());
            m_peerDataReceived = true;
            if (onDeliver && m_rxCount > 0)
                onDeliver(m_rxBuf.data(), m_rxCount);
            m_rxCount = 0;
        };

        auto applyFin = [&]()
        {
            m_peerDataReceived = true; // получен сегмент от пира
            sendAck();                 // пустой ACK для FIN разрешён
            if (m_peerFinReceived)
            {
                if (m_state == State::TimeWait)
                    enterTimeWait();
                return;
            }
            m_peerFinReceived = true;
            switch (m_state)
            {
            case State::Established: setState(State::CloseWait); break;
            case State::FinWait2:    enterTimeWait();            break;
            case State::TimeWait:    enterTimeWait();            break;
            default: break;
            }
        };

        if (m_peerFinReceived)
        {
            // Повторный FIN: пустой ACK для FIN разрешён.
            if (hasFin)
                applyFin();
            else
                sendAck();
            return;
        }

        if (s.sn == m_rcvNxt)
        {
            deliver(s.data);
            if (hasFin)
            {
                applyFin();
                return;
            }

            // Отдаём накопленные внеочередные сегменты, если цепочка сложилась.
            while (!m_peerFinReceived)
            {
                bool progressed = false;
                for (auto it = m_ooo.begin(); it != m_ooo.end(); ++it)
                {
                    if (it->sn != m_rcvNxt)
                        continue;
                    Segment seg = *it;
                    m_ooo.erase(it);
                    deliver(seg.data);
                    if (seg.flags & FIN)
                    {
                        applyFin();
                        return;
                    }
                    progressed = true;
                    break;
                }
                if (!progressed)
                    break;
            }
            // Маятник: ответный сегмент для приёма данных (кумулятивный ACK).
            sendAck();
            return;
        }

        // Внеочередной/дублирующий data-сегмент: буферизуем при необходимости
        // и отвечаем текущим ожидаемым AN, чтобы отправитель получил ответ.
        const uint8_t dist = static_cast<uint8_t>(s.sn - m_rcvNxt);
        if (dist > 0 && dist < 128)
        {
            bool exists = false;
            for (const Segment &o : m_ooo)
                if (o.sn == s.sn) { exists = true; break; }
            if (!exists)
            {
                Segment o;
                o.sn = s.sn;
                o.an = s.an;
                o.flags = static_cast<uint8_t>(s.flags & FIN);
                o.data = s.data;
                m_ooo.push_back(std::move(o));
            }
        }
        sendAck();
    }

    void Connection::tick()
    {
        const auto now = std::chrono::steady_clock::now();

        if (m_state == State::TimeWait && now >= m_twDeadline)
        {
            setState(State::Closed);
            return;
        }

        if (m_state == State::FinWait2 && now >= m_finWait2Deadline)
        {
            fail();
            return;
        }

        if (m_inFlight && now >= m_deadline)
        {
            if (++m_retries > MAX_RETRIES)
            {
                fail();
                return;
            }
            m_dupAcks = 0;
            // RTO: повторяем все неподтверждённые сегменты сообщения.
            for (const Segment &orig : m_unacked)
            {
                Segment seg = orig;
                if (seg.flags & ACK)
                    seg.an = m_rcvNxt;
                transmit(seg);
            }
            armTimer();
        }
    }

    static std::wstring bits8(uint8_t value)
    {
        std::wstring out(8, L'0');
        for (int i = 0; i < 8; ++i)
            out[static_cast<size_t>(i)] = ((value >> (7 - i)) & 1) ? L'1' : L'0';
        return out;
    }

    std::wstring format(const Segment &s)
    {
        std::wstring out = L"SN=" + bits8(s.sn) + L",AN=" + bits8(s.an);
        out += std::wstring(L",SYN=") + ((s.flags & SYN) ? L'1' : L'0');
        out += std::wstring(L",ACK=") + ((s.flags & ACK) ? L'1' : L'0');
        out += std::wstring(L",FIN=") + ((s.flags & FIN) ? L'1' : L'0');
        return out;
    }
}