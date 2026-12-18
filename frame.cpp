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

        const size_t dataLen = std::min(f.data.size(), MAX_DATA_LEN);
        bytes.insert(bytes.end(), f.data.begin(), f.data.begin() + dataLen);
        bytes.insert(bytes.end(), MAX_DATA_LEN - dataLen, 0x00); // добивка поля данных

        for (size_t i = 0; i < FCS_LEN; i++) {
            bytes.push_back(f.fcs[i]);
        }

        bytes.push_back(f.sn);
        bytes.push_back(f.an);
        bytes.push_back(f.flags);

        for (size_t i = 0; i < RESERVED_LEN; i++) {
            bytes.push_back(f.reserved[i]);
        }
        return bytes;
    }

    bool parseBody(const vector<uint8_t> &body, Frame &f) {
        if (body.size() < 1 + 1 + FCS_LEN + TCP_HEADER_LEN + RESERVED_LEN) {
            return false;
        }

        const size_t dataLen = body.size() - 1 - 1 - FCS_LEN - TCP_HEADER_LEN - RESERVED_LEN;
        if (dataLen > MAX_DATA_LEN)
            return false;

        f.messageStart = body[0];
        f.framesLeft = body[1];
        f.data.assign(body.begin() + 2, body.begin() + 2 + dataLen);

        for (size_t i = 0; i < FCS_LEN; i++) {
            f.fcs[i] = body[2 + dataLen + i];
        }

        const size_t tcpOffset = 2 + dataLen + FCS_LEN;
        f.sn = body[tcpOffset];
        f.an = body[tcpOffset + 1];
        f.flags = body[tcpOffset + 2];

        for (size_t i = 0; i < RESERVED_LEN; i++) {
            f.reserved[i] = body[tcpOffset + TCP_HEADER_LEN + i];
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

    // Jam-сигнал — серия из JAM_BYTES байт JAM_VALUE (вариант 1: 1 байт 0x10).
    static size_t findJam(const vector<uint8_t> &buf) {
        auto it = std::search_n(buf.begin(), buf.end(),
                                static_cast<size_t>(channel::JAM_BYTES), channel::JAM_VALUE);
        return it == buf.end() ? NOT_FOUND : static_cast<size_t>(it - buf.begin());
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

    vector<Frame> Receiver::feed(const uint8_t *p, size_t n) {
        m_buf.insert(m_buf.end(), p, p + n);
        vector<Frame> out;
        process(out);
        return out;
    }

    void Receiver::process(vector<Frame> &out) {
        auto detectCollision = [&](size_t limit) -> bool {
            const size_t jam = findJam(m_buf);
            if (jam == NOT_FOUND || jam >= limit)
                return false;

            m_buf.erase(m_buf.begin(), m_buf.begin() + jam + channel::JAM_BYTES);
            return true;
        };

        while (true) {
            const size_t start = findFlag(m_buf, 0);
            if (start == NOT_FOUND) {
                if (detectCollision(m_buf.size()))
                    continue;
                if (m_buf.size() > FLAG_LEN - 1)
                    m_buf.erase(m_buf.begin(), m_buf.end() - (FLAG_LEN - 1));
                return;
            }
            if (start > 0 && detectCollision(start))
                continue;                    // jam среди мусора до флага
            m_buf.erase(m_buf.begin(), m_buf.begin() + start);  // мусор до флага

            // Тело фиксированной длины: дестаффим всё, что есть, и берём первые BODY_LEN
            vector<uint8_t> raw = destuff(m_buf.data() + FLAG_LEN, m_buf.size() - FLAG_LEN);
            if (raw.size() < BODY_LEN) {
                if (detectCollision(m_buf.size()))
                    continue;
                return;                      // кадр ещё не пришёл целиком — ждём
            }

            vector<uint8_t> body(raw.begin(), raw.begin() + BODY_LEN);

            // Стаффинг детерминирован, поэтому его длина даёт размер кадра
            const size_t frameLen = stuff(body).bytes.size();
            if (m_buf.size() < frameLen) {
                if (detectCollision(m_buf.size()))
                    continue;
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
                if (m_buf.empty())
                    return;
                continue;
            }

            if (detectCollision(m_buf.size()))
                continue;

            // Сбойный кадр: если внутри уже есть флаг
            // следующей попытки, начинаем разбор заново с него.
            const size_t retry = findFlag(m_buf, FLAG_LEN);
            if (retry != NOT_FOUND && retry < frameLen) {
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

        // serializeBody() добивает данные до MAX_DATA_LEN, поэтому FCS
        // в стаффленном теле начинается после полного поля данных.
        const size_t fcsStart = 16 + MAX_DATA_LEN * 8;
        const size_t starts[4] = { 0, 8, 16, fcsStart };
        const size_t ends[4] = { 8, 16, 16 + dataBits, fcsStart + FCS_LEN * 8 };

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

        view.hasErrorRow = err.applied;

        long markBit = err.applied ? (long)(16 + err.byteIndex * 8 + err.bitIndex) : (long)(1L << 30);
        buildStuffedRow(sent, sentStuffed, markBit, view.afterError, view.errorUnderline);
        return view;
    }
}
