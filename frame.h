//
// Created by Михаил on 29.09.2026.
//

#pragma once
#include <cstdint>
#include <cstddef>
#include <chrono>
#include <string>
#include <vector>

namespace frame
{
    constexpr size_t  FLAG_LEN = 8;
    constexpr uint8_t FLAG[FLAG_LEN] = {'4', '5', '0', '5', '0', '1', '-', '1'};

    // Параметры кодирования (циклический код, вариант 1).
    // Расчёт длины поля FCS:
    //   k = MAX_DATA_LEN * 8 = 77 * 8 = 616 бит - максимальная длина поля данных;
    //   код должен исправлять одиночные ошибки, т.е. все n = k + r позиций ошибки
    //   должны давать различные ненулевые синдромы: 2^r >= n + 1 = k + r + 1;
    //   r = 9:  2^9  = 512  <  616 + 9  + 1 = 626  - не хватает;
    //   r = 10: 2^10 = 1024 >= 616 + 10 + 1 = 627  - хватает, r_min = 10 бит;
    //   округляем до байтов: ceil(10 / 8) = 2 байта = 16 бит = степень порождающего многочлена.
    //   g(x) = x^16 + x^12 + x^5 + 1 (0x1021) = (x + 1) * p(x), где период p(x) = 32767 >= n = 632,
    //   поэтому одиночная ошибка в любой из 632 позиций даёт уникальный синдром.
    // Один байт FCS был в исходном кадре, второй взят из резерва (RESERVED_LEN: 10 -> 9).
    // В ЛР6 ещё три байта резерва отведены под поля TCP: SN, AN и байт флагов.
    // Под обязательные нули конца кадра остаётся 6 байт, длина тела не меняется.
    constexpr size_t FCS_LEN        = 2;
    constexpr size_t TCP_HEADER_LEN = 3;    // SN(1) + AN(1) + флаги(1)
    constexpr size_t RESERVED_LEN   = 6;
    constexpr size_t SERVICE_LEN    = 2 + FCS_LEN;   // флаг начала сообщения + счётчик оставшихся кадров + FCS
    constexpr size_t MAX_FRAME_LEN  = 100;
    constexpr size_t MAX_DATA_LEN   = 77;

    constexpr size_t BODY_LEN      = SERVICE_LEN + MAX_DATA_LEN + TCP_HEADER_LEN + RESERVED_LEN;

    // Вставок не больше одной на 63 бита, то есть не больше байта на 63 байта тела
    constexpr size_t STUFF_SLACK     = (BODY_LEN + 62) / 63;
    constexpr size_t MAX_STUFFED_LEN = FLAG_LEN + BODY_LEN + STUFF_SLACK;

    // Вариант 1: кадр целиком (флаг + стаффленное тело) не длиннее 100 байт.
    static_assert(MAX_STUFFED_LEN <= MAX_FRAME_LEN, "frame is longer than 100 bytes");

    // | Флаг(8) | Начало(1) | Длина данных(1) | Данные(0..77 + добивка) | FCS(2) | SN(1) | AN(1) | Флаги(1) | Резерв(6 нулей) |
    // Второй служебный байт теперь хранит явную длину данных (0..77),
    // чтобы приёмник не отрезал значащие нулевые байты в конце полезной нагрузки.
    // Поля SN, AN и флаги занимают первые три байта бывшего девятибайтного резерва.
    // В режиме без TCP они нулевые, поэтому кадр побайтно совпадает с кадром ЛР4.
    struct Frame
    {
        uint8_t messageStart = 0;  // пока 0; в будущем 1 — первый кадр сообщения
        std::vector<uint8_t> data; // полезная нагрузка — произвольные байты (длина 0..MAX_DATA_LEN)
        uint8_t fcs[FCS_LEN] = {}; // циклический код только от поля данных
        uint8_t sn = 0;            // TCP sequence number, один байт
        uint8_t an = 0;            // TCP acknowledgment number, один байт
        uint8_t flags = 0;         // SYN=0x01, ACK=0x02, FIN=0x04
        uint8_t reserved[RESERVED_LEN] = {}; // обязательные нули: конец кадра
    };

    // Вероятность искажения кадра при включённой эмуляции ошибок, %.
    // Вариант 1 - 10 %, вариант 2 - 20 %, вариант 3 - 30 %, вариант 4 - 40 %.
    constexpr int ERROR_PERCENT = 10;

    // Эмуляция ошибки: с вероятностью percent % инвертирует один случайный бит
    // одного случайного байта в поле данных.
    struct ErrorInfo
    {
        bool applied = false;
        size_t byteIndex = 0;   // номер байта в поле данных
        int bitIndex = 0;       // номер бита в байте, 0 - старший (как при выводе)
    };
    ErrorInfo injectError(Frame &f, int percent);

    // Тело кадра (всё, кроме флага) в байтах
    std::vector<uint8_t> serializeBody(const Frame &f);
    bool parseBody(const std::vector<uint8_t> &body, Frame &f);

    struct StuffResult
    {
        std::vector<uint8_t> bytes;    // готово к отправке: флаг + стаффленное тело + добивка до байта
        std::vector<bool> bits;        // стаффленное тело побитно (без добивки)
        std::vector<bool> inserted;    // true — бит вставлен стаффингом
    };
    StuffResult stuff(const std::vector<uint8_t> &body);
    // n байт после флага (до следующего флага) -> исходное тело
    std::vector<uint8_t> destuff(const uint8_t *p, size_t n);

    // Для окна состояния
    std::wstring fieldNames();
    struct FrameView
    {
        std::wstring before;             // значения до стаффинга
        std::wstring after;              // после стаффинга
        std::vector<bool> afterUnderline;// маска подчёркивания для каждого символа after
        bool hasErrorRow = false;
        std::wstring afterError;         // после эмуляции ошибки (в том виде, как ушло в порт)
        std::vector<bool> errorUnderline;// подчёркнут искажённый бит
    };
    FrameView makeView(const Frame &f, const StuffResult &s);
    // f, s - кадр без искажения; sent, sentStuffed - кадр, фактически отправленный в порт
    FrameView makeView(const Frame &f, const StuffResult &s,
                       const Frame &sent, const StuffResult &sentStuffed, const ErrorInfo &err);

    // Сборщик кадров на приёмной стороне
    class Receiver
    {
    public:
        // Возвращает принятые кадры
        std::vector<Frame> feed(const uint8_t *p, size_t n);
        // Отдаёт последний кадр, если с приёма последнего байта прошло >= timeoutMs.
        // Нужен для кадра, за которым больше ничего не идёт: конец нулей резерва
        // иначе нечем подтвердить.
        std::vector<Frame> flush(int timeoutMs = 120);
    private:
        std::vector<uint8_t> m_buf;
        std::chrono::steady_clock::time_point m_lastByte;
        void process(std::vector<Frame> &out, bool isFinal);
    };
}

namespace crc
{
    uint16_t calculateFCS(const std::vector<uint8_t> &data);
    // Записывает FCS в кадр (только по полю данных)
    void setFCS(frame::Frame &f);
    // true - кадр цел или ошибка исправлена (данные исправлены на месте)
    bool IsCorrect(frame::Frame &f);
}
