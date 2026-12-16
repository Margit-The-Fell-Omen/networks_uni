//
// Created by Михаил on 29.09.2026.
//
#include "frame.h"
#include "channel.h"
#include <algorithm>
#include <chrono>
#include <random>

using namespace std;
namespace crc {
    constexpr uint16_t POLYNOMIAL = 0x1021;

    uint16_t calculateFCS(const vector <uint8_t>& data) {
        uint16_t fcs = 0x0000;
        for (uint8_t bite : data) {
            fcs ^= (static_cast<uint16_t>(bite) << 8);
            for (size_t i = 0; i < 8; i++) {
                if (fcs & 0x8000) {
                    fcs = (fcs << 1) ^ POLYNOMIAL;
                } else {
                    fcs = (fcs << 1);
                }
            }
        }
        return fcs;
    }

    void setFCS(frame::Frame& f) {
        uint16_t fcs = calculateFCS(f.data);
        f.fcs[0] = static_cast<uint8_t>(fcs >> 8);
        f.fcs[1] = static_cast<uint8_t>(fcs & 0xFF);
    }

    bool CorrectData(frame::Frame& f, uint16_t received_fcs);

    bool IsCorrect(frame::Frame& f) {
        uint16_t calculated_fcs = calculateFCS(f.data);
        uint16_t received_fcs = (static_cast<uint16_t>(f.fcs[0]) << 8) | f.fcs[1];

        if (calculated_fcs == received_fcs) {
            return true;
        } else {
            return CorrectData(f, received_fcs);
        }
    }

    bool CorrectData(frame::Frame& f, uint16_t received_fcs) {
        for (size_t byte_idx = 0; byte_idx < f.data.size(); ++byte_idx) {
            for (int bit_idx = 0; bit_idx < 8; ++bit_idx) {

                f.data[byte_idx] ^= (1 << bit_idx);

                if (calculateFCS(f.data) == received_fcs) {
                    return true;
                }

                f.data[byte_idx] ^= (1 << bit_idx);
            }
        }
        return false;
    }
}

namespace frame {
    static vector <int> bytesToBits (const uint8_t *data, size_t count) {
        vector <int> bits;

        for (size_t i = 0; i < count; i++) {
            for (int k = 7; k >= 0; k--) {
                int bit = (data[i] >> k) & 1;
                bits.push_back(bit);
            }
        }
        return bits;
    }

    static vector <uint8_t> bitsToBytes (const vector <int> &bits) {
        vector <uint8_t> bytes;
        uint8_t current = 0;
        int filled = 0;

        for (size_t i = 0; i < bits.size(); i++) {
            current = (current << 1) | (uint8_t)bits[i];
            filled++;
            if (filled == 8) {
                bytes.push_back(current);
                current = 0;
                filled = 0;
            }
        }
        if (filled > 0) {
            current = current << (8 - filled);
            bytes.push_back(current);
        }

        return bytes;
    }

    static uint64_t makeFlag64() {
        uint64_t flags = 0;
        for (size_t i = 0; i < FLAG_LEN; i++) {
            flags = (flags << 8) | FLAG[i];
        }
        return flags;
    }

    static const uint64_t FLAG64 = makeFlag64();
    static const uint64_t FLAG_START = FLAG64 >> 1;
    static const uint64_t LAST_63_BITS = (uint64_t(1) << 63) - 1;
    static const int STUFF_BIT = (FLAG64 & 1) ? 0 : 1;

    static void pushToWindow(uint64_t &window, int bit) {
        window = (window << 1) | (uint64_t)bit;
    }

    static bool flagStarting(uint64_t window) {
        return (window & LAST_63_BITS) == FLAG_START;
    }

    //Эмуляция ошибок
    ErrorInfo injectError(Frame &f, int percent) {
        static std::mt19937 rng(
            static_cast<unsigned>(std::random_device{}()) ^
            static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count()));

        ErrorInfo info;
        if (f.data.empty())
            return info;
        if (std::uniform_int_distribution<int>(0, 99)(rng) >= percent)
            return info;

        info.applied = true;
        info.byteIndex = std::uniform_int_distribution<size_t>(0, f.data.size() - 1)(rng);
        info.bitIndex = std::uniform_int_distribution<int>(0, 7)(rng);
        f.data[info.byteIndex] ^= static_cast<uint8_t>(0x80 >> info.bitIndex);
        return info;
    }

    //Сборка/разборка кадра
    std::vector<uint8_t> serializeBody(const Frame &f) {
        vector <uint8_t> bytes;
        bytes.push_back(f.messageStart);
        bytes.push_back(f.framesLeft);
        bytes.insert(bytes.end(), f.data.begin(), f.data.end());

        for (size_t i = 0; i < FCS_LEN; i++) {
            bytes.push_back(f.fcs[i]);
        }

        for (size_t i = 0; i < RESERVED_LEN; i++) {
            bytes.push_back(f.reserved[i]);
        }
        return bytes;
    }

    bool parseBody(const vector<uint8_t> &body, Frame &f) {
        if (body.size() < 1 + 1 + FCS_LEN + RESERVED_LEN) {
            return false;
        }

        size_t dataLen = body.size() - 1 - 1 - FCS_LEN - RESERVED_LEN;
        if (dataLen > MAX_DATA_LEN)
            return false;

        f.messageStart = body[0];
        f.framesLeft = body[1];
        f.data.assign(body.begin() + 2, body.begin() + dataLen + 2);

        for (size_t i = 0; i < FCS_LEN; i++) {
            f.fcs[i] = body[2 + dataLen + i];
        }

        for (size_t i = 0; i < RESERVED_LEN; i++) {
            f.reserved[i] = body[2 + FCS_LEN + dataLen + i];
            if (f.reserved[i] != 0)   // резерв обязан быть нулевым, иначе кадр сбойный
                return false;
        }

        // Нули в конце поля данных — добивка до фиксированного размера, а не данные
        while (!f.data.empty() && f.data.back() == 0)
            f.data.pop_back();

        return true;
    }

    //Битстаффинг для передатчика
    StuffResult stuff (const vector<uint8_t> &body) {
        StuffResult result;

        vector <int> input = bytesToBits(body.data(), body.size());
        uint64_t window = FLAG64;

        for (size_t i = 0; i < input.size(); i++) {
            pushToWindow(window, input[i]);
            result.bits.push_back(input[i] == 1);
            result.inserted.push_back(false);

            if (flagStarting(window)) {
                pushToWindow(window, STUFF_BIT);
                result.bits.push_back(STUFF_BIT == 1);
                result.inserted.push_back(true);
            }
        }

        vector <int> outBits(result.bits.begin(), result.bits.end());
        vector <uint8_t> packed = bitsToBytes(outBits);

        result.bytes.assign(FLAG, FLAG + FLAG_LEN);
        result.bytes.insert(result.bytes.end(), packed.begin(), packed.end());
        return result;
    }

    //Обратный битстаффинг для приёмника
    vector <uint8_t> destuff (const uint8_t *p, size_t n) {
        vector <int> input = bytesToBits(p, n);
        uint64_t window = FLAG64;
        vector <int> output;

        bool skipNext = false;

        for (size_t i = 0; i < input.size(); i++) {
            pushToWindow(window, input[i]);

            if (skipNext) {
                skipNext = false;
                continue;
            }

            output.push_back(input[i]);

            if (flagStarting(window)) {
                skipNext = true;
            }
        }

        output.resize(output.size() / 8 * 8);
        return bitsToBytes(output);
    }

    static constexpr size_t NOT_FOUND = static_cast<size_t>(-1);

    // Jam-сигнал — серия одинаковых байт (вариант 1: 4 байта 0xFF).
    // В корректном кадре такая серия не встречается: данные — UTF-8,
    // служебные поля короткие, резерв нулевой. Поэтому серия трактуется
    // приёмником как обнаруженная коллизия.
    static size_t findJam(const vector<uint8_t> &buf, size_t &runLen) {
        runLen = 0;
        const size_t jamLen = static_cast<size_t>(channel::JAM_BYTES);
        for (size_t i = 0; i + jamLen <= buf.size(); i++) {
            bool match = true;
            for (size_t k = 0; k < jamLen; k++) {
                if (buf[i + k] != channel::JAM_VALUE) {
                    match = false;
                    break;
                }
            }
            if (!match)
                continue;

            size_t end = i + jamLen;
            while (end < buf.size() && buf[end] == channel::JAM_VALUE)
                end++;
            runLen = end - i;
            return i;
        }
        return NOT_FOUND;
    }

    static size_t findFlag(const vector<uint8_t> &buf, size_t from) {
        for (size_t i = from; i + FLAG_LEN <= buf.size(); i++) {
            bool match = true;
            for (size_t k = 0; k < FLAG_LEN; k++) {
                if (buf[i + k] != FLAG[k]) {
                    match = false;
                    break;
                }
            }
            if (match)
                return i;
        }
        return NOT_FOUND;
    }

    Receiver::Receiver()
        : m_rng(static_cast<unsigned>(std::random_device{}()) ^
                static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count()))
    {
    }

    void Receiver::registerCollision() {
        ++m_collisions;

        // Стандартная двоичная экспоненциальная пауза:
        // после n-й коллизии k = random(0 .. 2^n - 1), задержка k * слот.
        const int n = std::min(m_collisions, 10);
        const int maxK = (1 << n) - 1;
        const int k = std::uniform_int_distribution<int>(0, maxK)(m_rng);
        const int delayMs = k * channel::SLOT_TIME_MS;

        m_backoffUntil = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(delayMs);
        m_backoffActive = true;

        if (m_onCollision)
            m_onCollision(m_collisions, delayMs);
    }

    vector<Frame> Receiver::feed(const uint8_t *p, size_t n) {
        m_buf.insert(m_buf.end(), p, p + n);
        m_lastByte = std::chrono::steady_clock::now();
        vector<Frame> out;
        process(out, false);
        return out;
    }

    vector<Frame> Receiver::flush(int timeoutMs) {
        vector<Frame> out;
        if (m_buf.empty())
            return out;

        if (m_backoffActive) {
            if (std::chrono::steady_clock::now() < m_backoffUntil)
                return out;                  // приёмник выдерживает случайную задержку

            process(out, false);             // задержка истекла — обрабатываем накопленное
            if (!out.empty() || m_buf.empty())
                return out;
        }

        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - m_lastByte).count();
        if (elapsed < timeoutMs)
            return out;

        process(out, true);
        return out;
    }

    void Receiver::process(vector<Frame> &out, bool isFinal) {
        while (true) {
            if (m_backoffActive) {
                if (std::chrono::steady_clock::now() < m_backoffUntil)
                    return;                  // байты копятся в буфере до конца задержки

                m_backoffActive = false;     // задержка истекла — снова прослушиваем канал
            }

            const size_t start = findFlag(m_buf, 0);
            size_t jamLen = 0;
            const size_t jam = findJam(m_buf, jamLen);

            if (start == NOT_FOUND) {
                if (jam != NOT_FOUND) {
                    // Jam без целого флага перед ним: коллизия оборвала даже флаг
                    m_buf.erase(m_buf.begin(), m_buf.begin() + jam + jamLen);
                    registerCollision();
                    continue;
                }
                if (isFinal) {
                    m_buf.clear();           // данных больше не будет — мусор выбрасываем
                    m_collisions = 0;
                }
                else if (m_buf.size() > FLAG_LEN - 1)
                    m_buf.erase(m_buf.begin(), m_buf.end() - (FLAG_LEN - 1));
                return;
            }

            if (jam != NOT_FOUND && jam < start) {
                // Jam среди мусора до следующего флага: оборванный кадр
                m_buf.erase(m_buf.begin(), m_buf.begin() + jam + jamLen);
                registerCollision();
                continue;
            }

            if (start > 0)
                m_buf.erase(m_buf.begin(), m_buf.begin() + start);  // мусор до флага

            // Тело фиксированной длины: дестаффим всё, что есть, и берём первые BODY_LEN
            vector<uint8_t> raw = destuff(m_buf.data() + FLAG_LEN, m_buf.size() - FLAG_LEN);
            if (raw.size() < BODY_LEN) {
                jamLen = 0;
                const size_t jamInFrame = findJam(m_buf, jamLen);
                if (jamInFrame != NOT_FOUND) {
                    m_buf.erase(m_buf.begin(), m_buf.begin() + jamInFrame + jamLen);
                    registerCollision();
                    continue;
                }
                if (isFinal) {
                    m_buf.clear();           // кадр так и не дослан
                    m_collisions = 0;
                }
                return;                      // кадр ещё не пришёл целиком — ждём
            }

            vector<uint8_t> body(raw.begin(), raw.begin() + BODY_LEN);

            // Стаффинг детерминирован, поэтому его длина даёт размер кадра
            const size_t frameLen = stuff(body).bytes.size();
            if (m_buf.size() < frameLen) {
                jamLen = 0;
                const size_t jamInFrame = findJam(m_buf, jamLen);
                if (jamInFrame != NOT_FOUND) {
                    m_buf.erase(m_buf.begin(), m_buf.begin() + jamInFrame + jamLen);
                    registerCollision();
                    continue;
                }
                return;
            }

            Frame f;
            bool ok = parseBody(body, f);
            if (ok) {
                // Кадр, разрушенный коллизией, не проходит FCS.
                // Проверяем копию: исходный кадр нужен интерфейсу,
                // чтобы показать и исправленную одиночную ошибку.
                Frame check = f;
                ok = crc::IsCorrect(check);
            }

            if (ok) {
                out.push_back(f);
                m_buf.erase(m_buf.begin(), m_buf.begin() + frameLen);
                m_collisions = 0;            // кадр принят — счётчик коллизий нового кадра
                if (m_buf.empty())
                    return;
                continue;
            }

            // Кадр не разобрался или не прошёл FCS. Если это обрыв при
            // коллизии, внутри буфера есть jam-сигнал — фиксируем коллизию
            // и запускаем случайную задержку.
            jamLen = 0;
            const size_t jamInFrame = findJam(m_buf, jamLen);
            if (jamInFrame != NOT_FOUND) {
                m_buf.erase(m_buf.begin(), m_buf.begin() + jamInFrame + jamLen);
                registerCollision();
                continue;
            }

            // Сбойный кадр без jam: если внутри уже есть флаг
            // следующей попытки, начинаем разбор заново с него. Флаг может
            // оказаться дальше frameLen, если кадр оборвался в конце.
            const size_t retry = findFlag(m_buf, FLAG_LEN);
            if (retry != NOT_FOUND) {
                m_buf.erase(m_buf.begin(), m_buf.begin() + retry);
                continue;
            }

            m_buf.erase(m_buf.begin(), m_buf.begin() + frameLen);
            if (m_buf.empty())
                return;
        }
    }

    static const size_t FIELD_COUNT = 5;

    static const wchar_t *FIELD_NAMES[FIELD_COUNT] = {
        L"Флаг", L"Начало сообщения", L"Осталось кадров", L"Данные", L"FCS"
    };

    constexpr size_t COLUMN_WIDTH[FIELD_COUNT] = { 72, 16, 16, 120, 20 };

    static std::wstring valueString(const uint8_t *p, size_t n) {
        std::wstring out;
        for (size_t i = 0; i < n; i++) {
            if (i)
                out += L',';
            for (int k = 7; k >= 0; k--)
                out += ((p[i] >> k) & 1) ? L'1' : L'0';
        }
        return out;
    }

    static void appendCentered(std::wstring &out, const std::wstring &value, size_t width) {
        size_t left = value.size() < width ? (width - value.size()) / 2 : 0;
        for (size_t i = 0; i < left; i++)
            out += L' ';
        out += value;
        for (size_t i = left + value.size(); i < width; i++)
            out += L' ';
    }

    std::wstring fieldNames() {
        std::wstring out;
        for (size_t k = 0; k < FIELD_COUNT; k++) {
            if (k)
                out += L' ';
            appendCentered(out, FIELD_NAMES[k], COLUMN_WIDTH[k]);
        }
        return out;
    }

    static void buildStuffedRow(const Frame &f, const StuffResult &s, long markBit,
                                std::wstring &outText, std::vector<bool> &outMask) {
        size_t dataBits = f.data.size() * 8;
        const size_t starts[4] = { 0, 8, 16, 16 + dataBits };
        const size_t ends[4] = { 8, 16, 16 + dataBits, 16 + dataBits + FCS_LEN * 8 };

        std::vector<std::wstring> groups[4];
        std::vector<std::vector<bool> > masks[4];

        size_t orig = 0;
        for (size_t j = 0; j < s.bits.size(); j++) {
            bool inserted = j < s.inserted.size() && s.inserted[j];
            size_t owner = inserted && orig > 0 ? orig - 1 : orig;

            int field = -1;
            for (int k = 0; k < 4; k++) {
                if (owner >= starts[k] && owner < ends[k]) {
                    field = k;
                    break;
                }
            }

            if (field < 0) {
                if (!inserted)
                    orig++;
                continue;
            }

            size_t group = (owner - starts[field]) / 8;
            while (groups[field].size() <= group) {
                groups[field].push_back(std::wstring());
                masks[field].push_back(std::vector<bool>());
            }

            groups[field][group] += s.bits[j] ? L'1' : L'0';
            bool mark = markBit < 0 ? inserted : (!inserted && (long)orig == markBit);
            masks[field][group].push_back(mark);

            if (!inserted)
                orig++;
        }

        std::wstring fields[4];
        std::vector<bool> fieldMasks[4];

        for (int k = 0; k < 4; k++) {
            for (size_t g = 0; g < groups[k].size(); g++) {
                if (g) {
                    fields[k] += L',';
                    fieldMasks[k].push_back(false);
                }
                fields[k] += groups[k][g];
                for (size_t b = 0; b < masks[k][g].size(); b++)
                    fieldMasks[k].push_back(static_cast<bool>(masks[k][g][b]));
            }
        }

        outText.clear();
        appendCentered(outText, valueString(FLAG, FLAG_LEN), COLUMN_WIDTH[0]);
        outMask.assign(outText.size(), false);

        int outOrder[4] = { 0, 1, 2, 3 };

        for (int i = 0; i < 4; i++) {
            int k = outOrder[i];

            outText += L' ';
            outMask.push_back(false);

            size_t width = COLUMN_WIDTH[i + 1];
            size_t left = fields[k].size() < width ? (width - fields[k].size()) / 2 : 0;

            for (size_t j = 0; j < left; j++) {
                outText += L' ';
                outMask.push_back(false);
            }

            outText += fields[k];
            for (size_t b = 0; b < fieldMasks[k].size(); b++)
                outMask.push_back(static_cast<bool>(fieldMasks[k][b]));

            for (size_t j = left + fields[k].size(); j < width; j++) {
                outText += L' ';
                outMask.push_back(false);
            }
        }
    }

    FrameView makeView(const Frame &f, const StuffResult &s) {
        FrameView view;

        appendCentered(view.before, valueString(FLAG, FLAG_LEN), COLUMN_WIDTH[0]);
        view.before += L' ';
        appendCentered(view.before, valueString(&f.messageStart, 1), COLUMN_WIDTH[1]);
        view.before += L' ';
        appendCentered(view.before, valueString(&f.framesLeft, 1), COLUMN_WIDTH[2]);
        view.before += L' ';

        appendCentered(view.before, valueString(f.data.data(), f.data.size()), COLUMN_WIDTH[3]);
        view.before += L' ';

        appendCentered(view.before, valueString(f.fcs, FCS_LEN), COLUMN_WIDTH[4]);

        buildStuffedRow(f, s, -1, view.after, view.afterUnderline);
        return view;
    }

    FrameView makeView(const Frame &f, const StuffResult &s,
                       const Frame &sent, const StuffResult &sentStuffed, const ErrorInfo &err) {
        FrameView view = makeView(f, s);

        long markBit = err.applied ? (long)(16 + err.byteIndex * 8 + err.bitIndex) : (long)(1L << 30);
        buildStuffedRow(sent, sentStuffed, markBit, view.afterError, view.errorUnderline);
        return view;
    }
}