//
// Created by Михаил on 02.12.2026.
//

#include "tcp.h"

#include <algorithm>
#include <utility>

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
        m_txCount = 0;
        m_txChunkLen = 0;
        m_txBaseSN = 0;
        m_txActive = false;
        m_txPlan.clear();
        m_rxCount = 0;
        m_rxSeen.fill(0);
        m_inFlight = false;
        m_unacked.clear();
        m_ooo.clear();
        m_retries = 0;
        m_dupAcks = 0;
        m_closeRequested = false;
        m_finSent = false;
        m_peerFinReceived = false;
        m_peerDataReceived = false;
        m_initiated = false;
        m_fastRetransmitted = false;
        m_gapAckSent = false;
        m_ackPending = false;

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
        const bool wasEmpty = m_unacked.empty();
        m_unacked.push_back(s);
        m_inFlight = true;
        if (wasEmpty) {
            m_retries = 0;
            m_dupAcks = 0;
            m_fastRetransmitted = false;
            armTimer();                 // таймер — по самому старому неподтверждённому
        }
        transmit(s);
    }

    void Connection::onLinkLoss()
    {
        // Кадр потерян в эмуляторе: RTO отсчитываем от момента потери.
        if (!m_inFlight || m_unacked.empty())
            return;
        armTimer();
    }

    void Connection::sendAck() {
        m_ackPending = false;       // этот ACK уже покрывает принятые данные
        Segment a;
        a.flags = ACK;
        a.sn = m_sndNxt;
        a.an = m_rcvNxt;
        transmit(a);
    }

    void Connection::retransmit() {
        // Повторяем сегмент, который начинается с самого старого
        // неподтверждённого байта (m_sndUna).
        if (m_unacked.empty())
            return;
        Segment *target = nullptr;
        for (Segment &u : m_unacked) {
            if (!u.data.empty() && u.sn == m_sndUna) {
                target = &u;
                break;
            }
        }
        if (!target) {
            if (!m_unacked.front().data.empty())
                return;                 // этот байт ещё даже не отправлен
            target = &m_unacked.front(); // SYN/FIN
        }
        Segment s = *target;
        if (s.flags & ACK)
            s.an = m_rcvNxt;
        armTimer();
        transmit(s);
    }

    void Connection::enterTimeWait() {
        m_twDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(TIME_WAIT_MS);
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
        m_ackPending = false;
        m_txActive = false;
        m_txPlan.clear();
        m_txCount = 0;
        m_txChunkLen = 0;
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
        m_initiated = true;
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
        if (n > TCP_BUFFER_SIZE)
            return false;                       // фиксированный буфер переполнен
        if (m_txActive && !(m_txPlan.empty() && m_txCount == 0))
            return false;                       // предыдущая порция ещё не отправлена

        if (n == 0)
            return true;

        // Держим суммарное окно (от m_sndUna до конца новой порции)
        // меньше 256 байт, иначе 8-битные SN/AN замыкаются.
        if (static_cast<unsigned>(static_cast<uint8_t>(m_sndNxt - m_sndUna)) + n >= 256)
            return false;

        for (size_t i = 0; i < n; ++i)
            m_txBuf[i] = p[i];

        m_txChunkLen = n;
        m_txCount = n;
        m_txBaseSN = m_sndNxt;
        m_sndNxt = static_cast<uint8_t>(m_sndNxt + n);
        m_txActive = true;
        m_txPlan.clear();
        for (size_t off = 0; off < n; off += MSS) {
            TxRange r;
            r.offset = off;
            r.length = std::min(MSS, n - off);
            m_txPlan.push_back(r);
        }

        if (m_reorder && m_txPlan.size() > 1) {
            // Перемешивание: меняются местами два соседних сегмента.
            const size_t i = std::uniform_int_distribution<size_t>(
                0, m_txPlan.size() - 2)(m_rng);
            std::swap(m_txPlan[i], m_txPlan[i + 1]);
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

        if (m_closeRequested && !m_finSent && m_peerDataReceived && m_unacked.empty()) {
            // Закрытие важнее незавершённого плана: не шлём данные после FIN.
            m_txActive = false;
            m_txPlan.clear();
            m_txCount = 0;
            m_txChunkLen = 0;
            Segment f;
            f.flags = FIN | ACK;
            f.sn = m_sndNxt;
            f.an = m_rcvNxt;
            m_finSent = true;
            m_ackPending = false;       // ACK уходит вместе с FIN
            setState(m_state == State::Established ? State::FinWait1 : State::LastAck);
            emitTracked(f);
            return;
        }

        if (m_txActive) {
            // Отправляем все сегменты буфера одним окном.
            bool sent = false;
            while (!m_txPlan.empty()) {
                const TxRange r = m_txPlan.front();
                m_txPlan.erase(m_txPlan.begin());
                Segment d;
                d.flags = ACK;
                d.sn = static_cast<uint8_t>(m_txBaseSN + r.offset);
                d.an = m_rcvNxt;
                d.data.assign(m_txBuf.begin() + static_cast<std::ptrdiff_t>(r.offset),
                              m_txBuf.begin() + static_cast<std::ptrdiff_t>(r.offset + r.length));
                m_txCount = (m_txCount > r.length) ? (m_txCount - r.length) : 0;
                emitTracked(d);
                sent = true;
            }
            if (sent)
                m_ackPending = false;   // ACK подтверждён вместе с данными
            return;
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
                    m_retries = 0;
                    m_dupAcks = 0;
                    m_fastRetransmitted = false;
                    m_peerIsn = s.sn;
                    m_rcvNxt = s.sn;
                    // Отдельный ACK рукопожатия; data-сегменты уйдут следом.
                    sendAck();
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
        if (!m_inFlight || m_unacked.empty())
            return;

        m_peerDataReceived = true;  // получено подтверждение/ответ от пира

        bool hasData = false;
        for (const Segment &u : m_unacked)
            if (!u.data.empty()) {
                hasData = true;
                break;
            }

        // SYN/SYN-ACK/FIN не занимают SN: их подтверждение приходит
        // с тем же an == m_sndNxt.
        if (!hasData)
        {
            if (s.an == m_sndNxt)
            {
                m_sndUna = m_sndNxt;
                m_dupAcks = 0;
                m_retries = 0;
                m_fastRetransmitted = false;
                m_unacked.clear();
                m_inFlight = false;
                onAllAcked();
            }
            return;
        }

        const uint8_t oldUna = m_sndUna;
        const uint8_t ackedBytes = static_cast<uint8_t>(s.an - oldUna);
        const uint8_t outstanding = static_cast<uint8_t>(m_sndNxt - oldUna);

        if (ackedBytes == 0)
        {
            // Дублирующий ACK: новых данных не подтверждает.
            // Для Fast Retransmit считаем только чистые ACK (без данных)
            // и только если сегмент с SN == m_sndUna уже отправлен.
            if (s.data.empty() && !(s.flags & (SYN | FIN)))
            {
                bool oldestSent = false;
                for (const Segment &u : m_unacked)
                    if (!u.data.empty() && u.sn == m_sndUna)
                    {
                        oldestSent = true;
                        break;
                    }
                if (oldestSent)
                {
                    ++m_dupAcks;
                    if (m_dupAcks >= DUP_ACK_LIMIT && !m_fastRetransmitted)
                    {
                        m_fastRetransmitted = true;
                        if (++m_retries > MAX_RETRIES)
                            fail();
                        else
                            retransmit();   // Fast Retransmit потерянного сегмента
                    }
                }
                else
                {
                    m_dupAcks = 0;
                }
            }
            return;
        }

        if (ackedBytes > outstanding)
            return;

        // Снимаем подтверждённые байты с неподтверждённых сегментов.
        // Сегменты могли уйти не по порядку (соседние переставлены).
        std::vector<Segment> remain;
        remain.reserve(m_unacked.size());
        for (Segment &u : m_unacked)
        {
            if (u.data.empty())
            {
                remain.push_back(std::move(u));
                continue;
            }
            const uint8_t startOff = static_cast<uint8_t>(u.sn - oldUna);
            const uint8_t endOff = static_cast<uint8_t>(startOff + u.data.size());
            if (startOff < ackedBytes)
            {
                if (endOff <= ackedBytes)
                    continue;           // сегмент подтверждён целиком
                const size_t cut = static_cast<size_t>(ackedBytes - startOff);
                u.data.erase(u.data.begin(),
                             u.data.begin() + static_cast<std::ptrdiff_t>(cut));
                u.sn = static_cast<uint8_t>(u.sn + cut);
            }
            remain.push_back(std::move(u));
        }
        m_unacked.swap(remain);
        m_sndUna = s.an;
        m_retries = 0;
        m_fastRetransmitted = false;
        m_dupAcks = 0;

        if (m_unacked.empty())
        {
            m_inFlight = false;
            if (m_txPlan.empty() && m_txCount == 0)
            {
                m_sndUna = m_sndNxt;
                m_txActive = false;
                m_txChunkLen = 0;
                onAllAcked();
            }
        }
        else
        {
            armTimer();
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

        auto seenByte = [&](uint8_t sn) -> bool
        {
            return (m_rxSeen[sn >> 6] >> (sn & 63)) & 1ULL;
        };
        auto markByte = [&](uint8_t sn)
        {
            m_rxSeen[sn >> 6] |= (1ULL << (sn & 63));
        };
        auto isSeen = [&](uint8_t sn, size_t len) -> bool
        {
            if (len == 0)
                return false;
            for (size_t i = 0; i < len; ++i)
                if (!seenByte(static_cast<uint8_t>(sn + i)))
                    return false;
            return true;
        };
        auto markSeen = [&](uint8_t sn, size_t len)
        {
            for (size_t i = 0; i < len; ++i)
                markByte(static_cast<uint8_t>(sn + i));
        };

        auto scheduleAck = [&]()
        {
            m_ackPending = true;
            m_ackDeadline = std::chrono::steady_clock::now() +
                std::chrono::milliseconds(ACK_DELAY_MS);
        };

        auto deliver = [&](const std::vector<uint8_t> &data, uint8_t sn)
        {
            if (data.empty())
                return;
            if (data.size() > TCP_BUFFER_SIZE - m_rxCount)
                return;
            for (uint8_t byte : data)
                m_rxBuf[m_rxCount++] = byte;

            markSeen(sn, data.size());
            // SN продвигается на число байт данных.
            m_rcvNxt = static_cast<uint8_t>(m_rcvNxt + data.size());
            m_gapAckSent = false;       // пропуск закрыт, следующий сбой — новый
            m_peerDataReceived = true;
            if (onDeliver && m_rxCount > 0)
                onDeliver(m_rxBuf.data(), m_rxCount);
            m_rxCount = 0;
            scheduleAck();              // если нет данных — уйдёт отложенный ACK
        };

        auto applyFin = [&]()
        {
            m_peerDataReceived = true; // получен FIN от пира
            if (m_peerFinReceived)
            {
                // Повторный FIN: подтверждаем только в TIME_WAIT.
                if (hasFin && m_state == State::TimeWait)
                {
                    sendAck();
                    enterTimeWait();
                }
                return;
            }
            m_peerFinReceived = true;
            switch (m_state)
            {
            case State::Established:
                // Четырёхстороннее закрытие: ACK на FIN, затем close()
                // отправит встречный FIN из CLOSE_WAIT (LAST_ACK).
                sendAck();
                setState(State::CloseWait);
                break;
            case State::FinWait2:
                sendAck();                 // финальный ACK для FIN пира
                enterTimeWait();
                break;
            case State::TimeWait:
                sendAck();
                enterTimeWait();
                break;
            default: break;
            }
        };

        if (m_peerFinReceived)
        {
            // Повторный FIN после закрытия: без пустых ACK на data.
            if (hasFin)
                applyFin();
            return;
        }

        if (s.sn == m_rcvNxt)
        {
            deliver(s.data, s.sn);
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
                    deliver(seg.data, seg.sn);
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
            // Пустой ACK на принятый по порядку data не шлём:
            // подтверждение уйдёт вместе со следующим data-сегментом.
            return;
        }

        // Дубликат уже принятого сегмента отбрасываем, но напоминаем
        // отправителю актуальный AN (например, после потери ACK или RTO).
        if (isSeen(s.sn, s.data.size()))
        {
            if (!m_gapAckSent)
                scheduleAck();
            return;
        }

        // Внеочередной data-сегмент (потеря/перемешивание): буферизуем
        // до закрытия пропуска и отправляем 3 fast retransmit ACK.
        // AN у всех трёх равен m_rcvNxt — тот же, что у последнего
        // предыдущего ACK, пока пропуск не закрыт.
        if (!s.data.empty())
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
                markSeen(s.sn, s.data.size());

                if (!m_gapAckSent)
                {
                    m_gapAckSent = true;
                    for (int i = 0; i < DUP_ACK_LIMIT; ++i)
                        sendAck();
                }
            }
        }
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

        // ACK без данных, если вместе с ним нечего отправить (нет очереди data).
        if (m_ackPending && now >= m_ackDeadline)
        {
            m_ackPending = false;
            if (m_state != State::Closed && m_state != State::Listen &&
                m_state != State::SynSent && m_state != State::SynRcvd)
                sendAck();
        }

        // RTO: повторяем все неподтверждённые сегменты (окно целиком),
        // чтобы восстановить и потерянный последний сегмент.
        if (m_inFlight && !m_unacked.empty() && now >= m_deadline)
        {
            if (++m_retries > MAX_RETRIES)
            {
                fail();
                return;
            }
            m_dupAcks = 0;
            m_fastRetransmitted = false;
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