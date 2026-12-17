#define NOMINMAX
#include <windows.h>
#include <richedit.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

#include "serial.h"
#include "frame.h"
#include "channel.h"
#include "tcp.h"
#include "link_emu.h"

static_assert(tcp::MSS == frame::MAX_DATA_LEN,
    "TCP segment size must match the frame data field");
static_assert(tcp::SYN == 0x01 && tcp::ACK == 0x02 && tcp::FIN == 0x04,
    "TCP flag bits must match the frame flag byte");

namespace
{
    const wchar_t* kControlClass = L"SerialChatControl";
    const wchar_t* kInputClass = L"SerialChatInput";
    const wchar_t* kOutputClass = L"SerialChatOutput";
    const wchar_t* kStatusClass = L"SerialChatStatus";

    const DWORD kBaudRates[] = { 1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200 };
    const int kBaudCount = 8;
    const int kDefaultBaudIndex = 3;

    const UINT WM_APP_RX = WM_APP + 1;
    const UINT_PTR kEngineTimer = 1;
    const UINT kEngineIntervalMs = 10;

    SerialPort g_serial;
    channel::Session g_session;
    tcp::Connection g_tcp;
    linkemu::Emulator g_link;

    struct TxJob
    {
        std::vector<uint8_t> bytes;
        frame::FrameView view;
        bool hasView = false;
        channel::Config config;
    };

    std::deque<TxJob> g_txQueue;

    HWND g_controlWnd = nullptr;
    HWND g_inputWnd = nullptr;
    HWND g_outputWnd = nullptr;
    HWND g_statusWnd = nullptr;

    HWND g_comboPort = nullptr;
    HWND g_comboBaud = nullptr;
    HWND g_checkErrors = nullptr;
    HWND g_checkMultiAccess = nullptr;
    HWND g_checkTcp = nullptr;
    HWND g_checkLink = nullptr;
    bool g_errorsEnabled = true;        // состояние чекбокса «Эмуляция ошибок»
    bool g_multiAccessEnabled = true;   // состояние чекбокса «Эмуляция множественного доступа»
    bool g_tcpEnabled = false;          // по умолчанию режим ЛР4
    bool g_linkEnabled = true;          // эмуляция недетерминированности СПД (только в TCP)
    bool g_errorsBeforeTcp = true;      // что восстановить при выключении TCP
    bool g_multiBeforeTcp = true;
    HWND g_inputEdit = nullptr;
    HWND g_outputEdit = nullptr;
    HWND g_statusTx = nullptr;
    HWND g_statusState = nullptr;
    HWND g_statusStarsTitle = nullptr;
    HWND g_statusStars = nullptr;
    HWND g_statusCounters = nullptr;
    HWND g_statusHead = nullptr;
    HWND g_statusView = nullptr;
    HWND g_statusTcpTitle = nullptr;
    HWND g_statusTcpState = nullptr;
    HWND g_statusTcpLog = nullptr;

    std::vector<std::wstring> g_ports;
    std::wstring g_currentPort;
    std::wstring g_pendingText;
    std::vector<uint8_t> g_tcpRxPending;   // неполные UTF-8 последовательности из TCP-потока
    std::deque<std::vector<uint8_t>> g_tcpChunks; // сообщение, нарезанное по размеру TCP-буфера
    bool g_tcpChunkLoaded = false;         // текущий кусок уже передан в TCP-буфер
    DWORD g_currentBaud = 9600;

    frame::Receiver g_receiver;

    const COLORREF kTxColor = RGB(0, 0, 0);
    const COLORREF kRxColor = RGB(0, 0, 200);

    WNDPROC g_oldInputEditProc = nullptr;
    HFONT g_font = nullptr;
    HFONT g_boldFont = nullptr;
    bool g_lastWasCR = false;
    bool g_portSelected = false;

    bool g_inputLocked = false;
    bool g_outputLocked = false;

    // Состояние, которое читает окно «Состояние».
    std::wstring g_stars;
    std::wstring g_lastEvent;
    int g_attempts = 0;
    int g_collisions = 0;
    int g_busyWaits = 0;
    channel::State g_lastState = channel::State::Idle;

    // Кадр, ожидающий вывода в окно «Состояние», и его метка для
    // последующего подчёркивания потерянных/переставленных кадров.
    struct PendingFrameView
    {
        frame::FrameView view;
        uint64_t tag = 0;
    };
    struct FrameTextRange
    {
        int start = 0;
        int end = 0;
    };
    std::deque<PendingFrameView> g_pendingViews;
    std::unordered_map<uint64_t, FrameTextRange> g_frameRanges;
    std::unordered_map<uint64_t, COLORREF> g_pendingFrameMarks;
    uint64_t g_nextFrameTag = 1;

    COLORREF g_stateColor = RGB(0, 0, 0);
    COLORREF g_starsColor = RGB(128, 128, 128);
}

static void SetFont(HWND hwnd)
{
    SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
}

static HWND CreateLabel(HWND parent, const wchar_t* text, int x, int y, int w, int h)
{
    HWND ctl = CreateWindowExW(0, L"STATIC", text,
        WS_CHILD | WS_VISIBLE | SS_LEFT,
        x, y, w, h, parent, nullptr, nullptr, nullptr);
    SetFont(ctl);
    return ctl;
}

static HWND CreateLabelRight(HWND parent, const wchar_t* text, int x, int y, int w, int h)
{
    HWND ctl = CreateWindowExW(0, L"STATIC", text,
        WS_CHILD | WS_VISIBLE | SS_RIGHT,
        x, y, w, h, parent, nullptr, nullptr, nullptr);
    SetFont(ctl);
    return ctl;
}

static HWND CreateStatusText(HWND parent, const wchar_t* text, int x, int y, int w, int h)
{
    HWND ctl = CreateWindowExW(0, L"EDIT", text,
        WS_CHILD | WS_VISIBLE | ES_READONLY | ES_LEFT,
        x, y, w, h, parent, nullptr, nullptr, nullptr);
    SetFont(ctl);
    return ctl;
}

static void SetLabel(HWND hwnd, const std::wstring& text)
{
    if (!hwnd)
        return;

    const int len = GetWindowTextLengthW(hwnd);
    std::wstring current(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(hwnd, current.data(), len + 1);
    current.resize(static_cast<size_t>(len));

    if (current != text)
        SetWindowTextW(hwnd, text.c_str());
}

static std::wstring StateText(channel::State state)
{
    switch (state)
    {
    case channel::State::Idle:         return L"ожидание";
    case channel::State::Done:         return L"свободен (кадр передан)";
    case channel::State::Error:        return L"ошибка";
    default:                           return channel::stateName(state);
    }
}

static COLORREF StateColor(channel::State state)
{
    switch (state)
    {
    case channel::State::Busy:         return RGB(180, 100, 0);
    case channel::State::Transmitting: return RGB(0, 90, 170);
    case channel::State::Collision:
    case channel::State::Jam:
    case channel::State::Error:        return RGB(200, 0, 0);
    case channel::State::Backoff:      return RGB(150, 0, 150);
    case channel::State::Done:         return RGB(0, 128, 0);
    default:                           return RGB(0, 0, 0);
    }
}

static void OnChannelState(channel::State state)
{
    g_lastState = state;

    switch (state)
    {
    case channel::State::Listening:
        g_lastEvent = L"Прослушивание канала";
        break;
    case channel::State::Busy:
        ++g_busyWaits;
        g_lastEvent = L"Канал занят, ожидание";
        break;
    case channel::State::Transmitting:
        ++g_attempts;
        g_lastEvent = L"Передача кадра";
        break;
    case channel::State::Collision:
    case channel::State::Jam:
    case channel::State::Backoff:
        break;
    case channel::State::Done:
        g_lastEvent = L"Кадр передан";
        break;
    case channel::State::Error:
        g_lastEvent = L"Кадр не передан";
        break;
    case channel::State::Cancelled:
        g_lastEvent = L"Передача отменена";
        break;
    default:
        break;
    }
}

static void OnChannelCollision(int byteIndex, int attempt)
{
    ++g_collisions;
    if (!g_stars.empty())
        g_stars += L' ';
    g_stars += L'*';

    wchar_t buf[128];
    wsprintfW(buf, L"Коллизия на байте %d (попытка %d)", byteIndex + 1, attempt);
    g_lastEvent = buf;
}

static void OnChannelBackoff(int delayMs)
{
    if (!g_lastEvent.empty())
        g_lastEvent += L", задержка " + std::to_wstring(delayMs) + L" мс";
    else
        g_lastEvent = L"Задержка " + std::to_wstring(delayMs) + L" мс";
}

static void OnSessionFinished()
{
    const channel::Result& result = g_session.result();

    g_attempts = result.attempts;
    g_collisions = result.collisions;
    g_busyWaits = result.busyWaits;

    if (result.cancelled)
    {
        g_lastState = channel::State::Cancelled;
        g_lastEvent = L"Передача отменена";
    }
    else if (result.success)
    {
        g_lastState = channel::State::Done;
        g_lastEvent = L"Кадр передан";
    }
    else
    {
        g_lastState = channel::State::Error;
        g_lastEvent = result.mediumError ? L"Ошибка обмена с портом" : L"Исчерпаны попытки передачи";
    }
}

static int AliveCount()
{
    int n = 0;
    if (g_controlWnd) ++n;
    if (g_inputWnd)   ++n;
    if (g_outputWnd)  ++n;
    if (g_statusWnd)  ++n;
    return n;
}

static bool IsLastRemaining()
{
    if (!g_inputWnd && !g_outputWnd)
        return false;

    if (AliveCount() > 1)
        return false;

    return true;
}

static bool CanCloseInput()
{
    if (!g_portSelected)
        return false;
    if (IsLastRemaining())
        return true;
    return !g_inputLocked;
}

static bool CanCloseOutput()
{
    if (!g_portSelected)
        return false;
    if (IsLastRemaining())
        return true;
    return !g_outputLocked;
}

static void UpdateCloseButtons()
{
    if (g_controlWnd) {
        HMENU menu = GetSystemMenu(g_controlWnd, FALSE);
        if (menu) {
            EnableMenuItem(menu, SC_CLOSE, MF_BYCOMMAND | MF_ENABLED);
            DrawMenuBar(g_controlWnd);
        }
    }

    if (g_inputWnd) {
        HMENU menu = GetSystemMenu(g_inputWnd, FALSE);
        if (menu) {
            UINT flags = CanCloseInput() ? MF_ENABLED : MF_GRAYED;
            EnableMenuItem(menu, SC_CLOSE, MF_BYCOMMAND | flags);
            DrawMenuBar(g_inputWnd);
        }
    }

    if (g_outputWnd) {
        HMENU menu = GetSystemMenu(g_outputWnd, FALSE);
        if (menu) {
            UINT flags = CanCloseOutput() ? MF_ENABLED : MF_GRAYED;
            EnableMenuItem(menu, SC_CLOSE, MF_BYCOMMAND | flags);
            DrawMenuBar(g_outputWnd);
        }
    }

    if (g_statusWnd) {
        HMENU menu = GetSystemMenu(g_statusWnd, FALSE);
        if (menu) {
            UINT flags = g_portSelected ? MF_ENABLED : MF_GRAYED;
            EnableMenuItem(menu, SC_CLOSE, MF_BYCOMMAND | flags);
            DrawMenuBar(g_statusWnd);
        }
    }
}

static void FillPortCombo()
{
    wchar_t current[64] = L"";
    GetWindowTextW(g_comboPort, current, 64);

    SendMessageW(g_comboPort, CB_RESETCONTENT, 0, 0);
    g_ports = g_serial.enumeratePorts();

    int select = -1;
    for (size_t i = 0; i < g_ports.size(); ++i) {
        SendMessageW(g_comboPort, CB_ADDSTRING, 0,
            reinterpret_cast<LPARAM>(g_ports[i].c_str()));
        if (current[0] && g_ports[i] == current)
            select = static_cast<int>(i);
    }
    SendMessageW(g_comboPort, CB_SETCURSEL, select, 0);
}

static void AppendToEdit(HWND edit, const wchar_t* text)
{
    int len = GetWindowTextLengthW(edit);
    SendMessageW(edit, EM_SETREADONLY, FALSE, 0);
    SendMessageW(edit, EM_SETSEL, len, len);
    SendMessageW(edit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text));
    SendMessageW(edit, EM_SETREADONLY, TRUE, 0);
    SendMessageW(edit, EM_SCROLLCARET, 0, 0);
}

static void AppendOutputChar(wchar_t ch)
{
    if (ch == L'\r') {
        AppendToEdit(g_outputEdit, L"\r\n");
        g_lastWasCR = true;
    }
    else if (ch == L'\n') {
        if (!g_lastWasCR)
            AppendToEdit(g_outputEdit, L"\r\n");
        g_lastWasCR = false;
    }
    else {
        wchar_t s[2] = { ch, 0 };
        AppendToEdit(g_outputEdit, s);
        g_lastWasCR = false;
    }
}

static HWND CreateFrameView(HWND parent, int x, int y, int w, int h, bool scroll)
{
    DWORD style = WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY;
    if (scroll)
        style |= WS_VSCROLL | WS_HSCROLL | ES_AUTOVSCROLL;

    HWND ctl = CreateWindowExW(WS_EX_CLIENTEDGE, MSFTEDIT_CLASS, L"",
        style, x, y, w, h, parent, nullptr, nullptr, nullptr);
    SetFont(ctl);

    CHARFORMATW cf = {};
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_FACE | CFM_SIZE | CFM_CHARSET;
    cf.yHeight = 10 * 20;
    cf.bCharSet = DEFAULT_CHARSET;
    lstrcpynW(cf.szFaceName, L"Consolas", LF_FACESIZE);
    SendMessageW(ctl, EM_SETCHARFORMAT, SCF_DEFAULT, reinterpret_cast<LPARAM>(&cf));

    SendMessageW(ctl, EM_EXLIMITTEXT, static_cast<WPARAM>(0x7FFFFFFE), 0);
    SendMessageW(ctl, EM_SETTARGETDEVICE, 0, 0);
    return ctl;
}

// Заголовок полей должен быть виден целиком. Если при текущем DPI он шире окна,
// уменьшаем только его шрифт, чтобы все пять названий остались в одной строке.
static void FitFrameHeaderFont(HWND header, const std::wstring& text)
{
    if (!header)
        return;

    RECT rc = {};
    GetClientRect(header, &rc);
    const int avail = rc.right - 8;
    if (avail <= 0)
        return;

    HDC dc = GetDC(header);
    if (!dc)
        return;

    const int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    HFONT probe = CreateFontW(-MulDiv(10, dpi, 72), 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_MODERN, L"Consolas");
    HGDIOBJ old = SelectObject(dc, probe);
    SIZE extent = {};
    GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &extent);
    SelectObject(dc, old);
    DeleteObject(probe);
    ReleaseDC(header, dc);

    if (extent.cx <= avail)
        return;

    const int height = std::max(100, static_cast<int>(200 * avail / extent.cx));

    CHARFORMATW cf = {};
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_FACE | CFM_SIZE | CFM_CHARSET;
    cf.yHeight = height;
    cf.bCharSet = DEFAULT_CHARSET;
    lstrcpynW(cf.szFaceName, L"Consolas", LF_FACESIZE);
    SendMessageW(header, EM_SETCHARFORMAT, SCF_DEFAULT, reinterpret_cast<LPARAM>(&cf));
}

static void AppendRichText(HWND edit, const std::wstring& text, const std::vector<bool>& underline,
                           COLORREF color, bool keepAtStart = false)
{
    if (!edit)
        return;

    int len = GetWindowTextLengthW(edit);
    SendMessageW(edit, EM_SETREADONLY, FALSE, 0);
    SendMessageW(edit, EM_SETSEL, len, len);

    size_t i = 0;
    while (i < text.size()) {
        bool u = i < underline.size() && underline[i];
        size_t j = i;
        while (j < text.size() && (j < underline.size() && underline[j]) == u)
            ++j;

        CHARFORMATW cf = {};
        cf.cbSize = sizeof(cf);
        cf.dwMask = CFM_UNDERLINE | CFM_COLOR;
        cf.dwEffects = u ? CFE_UNDERLINE : 0;
        cf.crTextColor = color;
        SendMessageW(edit, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&cf));

        std::wstring run = text.substr(i, j - i);
        SendMessageW(edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(run.c_str()));
        i = j;
    }

    SendMessageW(edit, EM_SETREADONLY, TRUE, 0);
    if (keepAtStart) {
        // Заголовок всегда показываем с начала, даже если он не влез в строку.
        SendMessageW(edit, EM_SETSEL, 0, 0);
        SendMessageW(edit, EM_SCROLLCARET, 0, 0);
        SendMessageW(edit, WM_VSCROLL, SB_TOP, 0);
        SendMessageW(edit, WM_HSCROLL, SB_LEFT, 0);
    } else {
        SendMessageW(edit, EM_SCROLLCARET, 0, 0);
        SendMessageW(edit, WM_VSCROLL, SB_BOTTOM, 0);
        SendMessageW(edit, WM_HSCROLL, SB_LEFT, 0);
    }
}

static std::wstring FromUtf8(const std::vector<uint8_t>& data)
{
    if (data.empty())
        return std::wstring();

    int n = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(data.data()),
        static_cast<int>(data.size()), nullptr, 0);
    std::wstring text(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(data.data()),
        static_cast<int>(data.size()), text.data(), n);
    return text;
}

static int Utf8SequenceLength(uint8_t byte)
{
    if (byte < 0x80)
        return 1;
    if ((byte & 0xE0) == 0xC0)
        return 2;
    if ((byte & 0xF0) == 0xE0)
        return 3;
    if ((byte & 0xF8) == 0xF0)
        return 4;
    return 0;
}

// TCP — поток байтов, поэтому граница сегмента может попасть внутрь UTF-8.
// Неполную последовательность держим до следующего сегмента.
static void AppendTcpData(const uint8_t *data, size_t size)
{
    if (!g_outputEdit) {
        g_tcpRxPending.clear();
        return;
    }
    if (!data || size == 0)
        return;

    g_tcpRxPending.insert(g_tcpRxPending.end(), data, data + size);

    size_t i = 0;
    while (i < g_tcpRxPending.size()) {
        const int need = Utf8SequenceLength(g_tcpRxPending[i]);
        if (need <= 0) {
            ++i;                       // одиночный мусорный байт
            continue;
        }
        if (i + static_cast<size_t>(need) > g_tcpRxPending.size())
            break;                     // ждём остаток последовательности

        wchar_t chars[4] = {};
        const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            reinterpret_cast<const char*>(g_tcpRxPending.data() + i), need, chars, 4);
        if (count <= 0) {
            ++i;
            continue;
        }

        for (int k = 0; k < count; ++k)
            AppendOutputChar(chars[k]);
        i += static_cast<size_t>(need);
    }

    if (i > 0)
        g_tcpRxPending.erase(g_tcpRxPending.begin(), g_tcpRxPending.begin() + static_cast<std::ptrdiff_t>(i));
}

// Формат строки: SN=...,AN=...,SYN=...,ACK=...,FIN=...
// Поля одного сегмента разделены запятыми, сегменты — пробелами.
static void AppendTcpLog(const std::wstring& text)
{
    if (!g_statusTcpLog)
        return;
    const std::wstring line = text + L"    ";
    AppendToEdit(g_statusTcpLog, line.c_str());
}

static void AppendTxFrameView(HWND view, const frame::FrameView& fv, COLORREF color)
{
    std::wstring text;
    std::vector<bool> mask;

    text += fv.before + L"\r\n";
    mask.insert(mask.end(), fv.before.size(), false);
    mask.push_back(false);
    mask.push_back(false);

    text += fv.after + L"\r\n";
    mask.insert(mask.end(), fv.afterUnderline.begin(), fv.afterUnderline.end());
    mask.push_back(false);
    mask.push_back(false);

    if (fv.hasErrorRow) {
        text += fv.afterError + L"\r\n";
        mask.insert(mask.end(), fv.errorUnderline.begin(), fv.errorUnderline.end());
        mask.push_back(false);
        mask.push_back(false);
    }

    AppendRichText(view, text, mask, color);
}

static void AppendRxFrameView(HWND view, const frame::FrameView& fv, COLORREF color)
{
    std::wstring text;
    std::vector<bool> mask;

    if (fv.hasErrorRow) {
        text += fv.afterError + L"\r\n";
        mask.insert(mask.end(), fv.errorUnderline.begin(), fv.errorUnderline.end());
        mask.push_back(false);
        mask.push_back(false);
    }

    text += fv.before + L"\r\n";
    mask.insert(mask.end(), fv.before.size(), false);
    mask.push_back(false);
    mask.push_back(false);

    text += fv.after + L"\r\n";
    mask.insert(mask.end(), fv.afterUnderline.begin(), fv.afterUnderline.end());
    mask.push_back(false);
    mask.push_back(false);

    AppendRichText(view, text, mask, color);
}

// Возвращает конец текста в системе координат EM_SETSEL/EM_EXGETSEL.
// GetWindowTextLengthW для RichEdit считает переводы строк иначе, поэтому
// для диапазонов форматирования используем именно EM_EXGETSEL.
static int FrameViewEnd(HWND view)
{
    if (!view)
        return 0;

    const int len = GetWindowTextLengthW(view);
    SendMessageW(view, EM_SETSEL, len, len);
    CHARRANGE cr = {};
    SendMessageW(view, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&cr));
    return static_cast<int>(cr.cpMax);
}

// Подчёркивает готовый блок кадра в окне «Состояние». Цвет:
// потерян — красный, переставлен — фиолетовый.
static void ApplyFrameUnderline(int start, int end, COLORREF color)
{
    if (!g_statusView)
        return;

    const int len = FrameViewEnd(g_statusView);
    if (start < 0 || end <= start || end > len)
        return;

    SendMessageW(g_statusView, EM_SETREADONLY, FALSE, 0);
    SendMessageW(g_statusView, EM_SETSEL, start, end);

    CHARFORMATW cf = {};
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_UNDERLINE | CFM_COLOR;
    cf.dwEffects = CFE_UNDERLINE;
    cf.crTextColor = color;
    SendMessageW(g_statusView, EM_SETCHARFORMAT, SCF_SELECTION,
        reinterpret_cast<LPARAM>(&cf));

    SendMessageW(g_statusView, EM_SETSEL, len, len);
    SendMessageW(g_statusView, EM_SETREADONLY, TRUE, 0);
    SendMessageW(g_statusView, EM_SCROLLCARET, 0, 0);
    SendMessageW(g_statusView, WM_VSCROLL, SB_BOTTOM, 0);
}

static void MarkFrame(uint64_t tag, COLORREF color)
{
    if (tag == 0)
        return;

    auto it = g_frameRanges.find(tag);
    if (it == g_frameRanges.end())
    {
        // Кадр ещё не выведен в окно состояния — запомним пометку.
        g_pendingFrameMarks[tag] = color;
        return;
    }

    const FrameTextRange range = it->second;
    g_frameRanges.erase(it);
    ApplyFrameUnderline(range.start, range.end, color);
}

static void SendFrameData(const std::vector<uint8_t>& data)
{
    if (!g_serial.isOpen())
        return;

    frame::Frame f;
    f.data = data;
    crc::setFCS(f);                                   // FCS считается только по полю данных

    // эмуляция ошибки непосредственно перед передачей
    frame::Frame sent = f;
    frame::ErrorInfo err;
    if (g_errorsEnabled)
        err = frame::injectError(sent, frame::ERROR_PERCENT);

    frame::Frame view = f;                            // в окно состояния — без добивки
    frame::Frame viewSent = sent;

    // Добивка до фиксированного поля данных выполняется в serializeBody().

    frame::StuffResult clean = frame::stuff(frame::serializeBody(f));
    frame::StuffResult s = err.applied ? frame::stuff(frame::serializeBody(sent)) : clean;

    TxJob job;
    job.bytes = s.bytes;
    {
        frame::StuffResult viewClean = frame::stuff(frame::serializeBody(view));
        frame::StuffResult viewS = err.applied ? frame::stuff(frame::serializeBody(viewSent))
                                               : viewClean;
        job.view = frame::makeView(view, viewClean, viewSent, viewS, err);
    }
    job.hasView = true;
    job.config.enabled = g_multiAccessEnabled;
    // Порция зависит от скорости порта, чтобы окно не замирало на медленном канале.
    job.config.chunkBytes = std::max(1, std::min(16, static_cast<int>(g_currentBaud / 1000)));
    g_txQueue.push_back(std::move(job));
}

static void SendTcpSegment(const tcp::Segment& segment)
{
    if (!g_tcpEnabled || !g_serial.isOpen())
        return;

    frame::Frame f;
    f.sn = segment.sn;
    f.an = segment.an;
    f.flags = segment.flags;
    f.data = segment.data;
    crc::setFCS(f);                                   // FCS по-прежнему только по данным

    frame::Frame view = f;                            // в окно состояния — без добивки

    frame::StuffResult stuffed = frame::stuff(frame::serializeBody(f));
    frame::StuffResult viewStuffed = frame::stuff(frame::serializeBody(view));

    TxJob job;
    job.bytes = std::move(stuffed.bytes);
    job.view = frame::makeView(view, viewStuffed);
    job.hasView = true;
    job.config.enabled = false;                       // при TCP эмуляция моноканала выключена
    job.config.chunkBytes = std::max(1, std::min(16, static_cast<int>(g_currentBaud / 1000)));

    if (g_linkEnabled) {
        // Эмулятор хранит только байты, поэтому кадр показываем сразу,
        // а не после задержки/потери. Метка связывает кадр с событием СПД.
        const uint64_t tag = g_nextFrameTag++;
        g_pendingViews.push_back({std::move(job.view), tag});
        job.hasView = false;
        g_link.push(std::move(job.bytes), tag);
    } else {
        g_txQueue.push_back(std::move(job));
    }
}

// Автоматическое управление соединением:
// - Enter при пустом соединении открывает его;
// - после отправки всего сообщения соединение закрывается;
// - если сообщение длиннее TCP_BUFFER_SIZE, между кусками
//   соединение закрывается и открывается заново.
static void PumpTcpApp()
{
    if (!g_tcpEnabled || !g_portSelected)
        return;

    const tcp::State state = g_tcp.state();

    if (g_tcpChunks.empty()) {
        if (state == tcp::State::Closed)
            g_tcp.listen();
        return;
    }

    switch (state) {
    case tcp::State::Closed:
    case tcp::State::Listen:
        g_tcp.connect();
        return;

    case tcp::State::SynSent:
    case tcp::State::SynRcvd:
    case tcp::State::CloseWait:
    case tcp::State::FinWait1:
    case tcp::State::FinWait2:
    case tcp::State::LastAck:
    case tcp::State::TimeWait:
        return;

    case tcp::State::Established:
        break;
    }

    if (!g_tcpChunkLoaded) {
        const std::vector<uint8_t>& chunk = g_tcpChunks.front();
        if (!g_tcp.send(chunk.data(), chunk.size()))
            return;
        g_tcpChunkLoaded = true;
    }

    if (g_tcp.txIdle()) {
        g_tcpChunks.pop_front();
        g_tcpChunkLoaded = false;
        // Закрываем текущее соединение. Если остались куски,
        // после Closed будет открыто новое соединение.
        g_tcp.close();
    }
}

static void QueueTcpMessage(const std::wstring& line)
{
    std::wstring text = line + L"\r";
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
        nullptr, 0, nullptr, nullptr);
    if (size <= 0)
        return;

    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
        reinterpret_cast<char*>(bytes.data()), size, nullptr, nullptr);

    for (size_t offset = 0; offset < bytes.size(); offset += tcp::TCP_BUFFER_SIZE) {
        const size_t count = std::min(tcp::TCP_BUFFER_SIZE, bytes.size() - offset);
        g_tcpChunks.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                                 bytes.begin() + static_cast<std::ptrdiff_t>(offset + count));
    }

    PumpTcpApp();
}

static void SendLine(const std::wstring& line)
{
    if (g_tcpEnabled) {
        QueueTcpMessage(line);
        return;
    }

    std::wstring text = line + L"\r";
    std::vector<uint8_t> current;

    for (size_t i = 0; i < text.size(); i++) {
        char buf[4];
        int n = WideCharToMultiByte(CP_UTF8, 0, &text[i], 1, buf, 4, nullptr, nullptr);
        if (n <= 0)
            continue;

        if (current.size() + n > frame::MAX_DATA_LEN) {
            SendFrameData(current);
            current.clear();
        }
        current.insert(current.end(), reinterpret_cast<uint8_t*>(buf), reinterpret_cast<uint8_t*>(buf) + n);
    }

    if (!current.empty())
        SendFrameData(current);
}

static void UpdateTcpStateLabel()
{
    if (!g_statusTcpState)
        return;

    std::wstring text = L"TCP: ";
    if (g_tcpEnabled)
        text += tcp::stateName(g_tcp.state());
    else
        text += L"выключен";
    SetLabel(g_statusTcpState, text);
}

static void RefreshStatus()
{
    if (g_statusTx)
        SetLabel(g_statusTx, L"Передано байт: " + std::to_wstring(g_serial.transmitted()));

    UpdateTcpStateLabel();

    if (g_statusState)
    {
        std::wstring text = L"Состояние канала: ";
        COLORREF color = StateColor(g_lastState);

        if (!g_multiAccessEnabled && !g_session.running())
        {
            text += L"эмуляция выключена";
            color = RGB(110, 110, 110);
        }
        else
        {
            text += StateText(g_lastState);
        }

        SetLabel(g_statusState, text);
        if (color != g_stateColor)
        {
            g_stateColor = color;
            InvalidateRect(g_statusState, nullptr, TRUE);
        }
    }

    if (g_statusStars)
    {
        SetLabel(g_statusStars, g_stars.empty() ? L"—" : g_stars);

        const COLORREF color = g_stars.empty() ? RGB(128, 128, 128) : RGB(200, 0, 0);
        if (color != g_starsColor)
        {
            g_starsColor = color;
            InvalidateRect(g_statusStars, nullptr, TRUE);
        }
    }

    if (g_statusCounters)
    {
        wchar_t buf[512];
        wsprintfW(buf, L"Попытки: %d   Коллизий: %d   Ожиданий канала: %d",
                  g_attempts, g_collisions, g_busyWaits);
        std::wstring counters = buf;
        if (!g_lastEvent.empty())
            counters += L"   |   " + g_lastEvent;
        SetLabel(g_statusCounters, counters);
    }

    if (g_statusView)
    {
        if (!g_pendingViews.empty())
        {
            for (const PendingFrameView& pending : g_pendingViews)
            {
                const int start = FrameViewEnd(g_statusView);
                AppendTxFrameView(g_statusView, pending.view, kTxColor);
                const int end = FrameViewEnd(g_statusView);
                if (pending.tag != 0 && end > start)
                {
                    g_frameRanges[pending.tag] = FrameTextRange{start, end};

                    auto mark = g_pendingFrameMarks.find(pending.tag);
                    if (mark != g_pendingFrameMarks.end())
                    {
                        ApplyFrameUnderline(start, end, mark->second);
                        g_pendingFrameMarks.erase(mark);
                    }
                }
            }
            g_pendingViews.clear();
        }
    }
    else
    {
        g_pendingViews.clear();
    }
}

static void StartNextFrame()
{
    if (g_session.running() || g_txQueue.empty())
        return;

    TxJob job = std::move(g_txQueue.front());
    g_txQueue.pop_front();

    g_stars.clear();
    g_attempts = 0;
    g_collisions = 0;
    g_busyWaits = 0;
    g_lastState = channel::State::Listening;
    g_lastEvent = L"Кадр подготовлен к передаче";
    if (job.hasView)
        g_pendingViews.push_back({std::move(job.view), 0});

    g_session.start(std::move(job.bytes), job.config);
}

static void EngineTick()
{
    if (g_tcpEnabled) {
        g_tcp.tick();
        PumpTcpApp();
        if (g_linkEnabled) {
            std::vector<uint8_t> bytes;
            while (g_link.pop(bytes)) {
                TxJob job;
                job.bytes = std::move(bytes);
                job.config.enabled = false;
                job.config.chunkBytes = std::max(1, std::min(16,
                    static_cast<int>(g_currentBaud / 1000)));
                g_txQueue.push_back(std::move(job));
            }
        }
    }

    bool justStarted = false;

    if (!g_session.running() && !g_txQueue.empty())
    {
        StartNextFrame();
        justStarted = true;
    }

    if (g_session.running() && !justStarted)
    {
        if (!g_session.tick())
            OnSessionFinished();
    }

    RefreshStatus();
}

static void CheckAllWindowsClosed()
{
    if (!g_controlWnd && !g_inputWnd && !g_outputWnd && !g_statusWnd)
        PostQuitMessage(0);
}

static void DestroyAllWindows()
{
    if (g_outputWnd)  DestroyWindow(g_outputWnd);
    if (g_inputWnd)   DestroyWindow(g_inputWnd);
    if (g_statusWnd)  DestroyWindow(g_statusWnd);
    if (g_controlWnd) DestroyWindow(g_controlWnd);
}

static void CaretToEnd(HWND hwnd)
{
    int len = GetWindowTextLengthW(hwnd);
    SendMessageW(hwnd, EM_SETSEL, len, len);
}

static LRESULT CALLBACK InputEditProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CHAR: {
        if (wParam == L'\b' || wParam == 0x7F)
            return 0;

        CaretToEnd(hwnd);

        wchar_t ch = static_cast<wchar_t>(wParam);
        if (ch == L'\r') {
            SendLine(g_pendingText);
            g_pendingText.clear();
        }
        else if (ch >= 0x20) {
            g_pendingText += ch;
        }
        break;
    }

    case WM_KEYDOWN:
    case WM_KEYUP:
        if (GetKeyState(VK_CONTROL) < 0) {
            if (wParam == 'V' || wParam == 'X' || wParam == 'Z')
                return 0;
        }
        switch (wParam) {
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
        case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
        case VK_DELETE: case VK_BACK:
            CaretToEnd(hwnd);
            return 0;
        }
        break;

    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
        CaretToEnd(hwnd);
        SetFocus(hwnd);
        return 0;

    case WM_PASTE:
    case WM_CUT:
    case WM_CLEAR:
    case WM_UNDO:
    case WM_CONTEXTMENU:
        return 0;

    case WM_SETFOCUS:
        CaretToEnd(hwnd);
        break;
    }

    return CallWindowProcW(g_oldInputEditProc, hwnd, msg, wParam, lParam);
}

static void UpdateTcpControls()
{
    if (g_checkTcp)
        SendMessageW(g_checkTcp, BM_SETCHECK, g_tcpEnabled ? BST_CHECKED : BST_UNCHECKED, 0);

    if (g_checkErrors) {
        SendMessageW(g_checkErrors, BM_SETCHECK, g_errorsEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(g_checkErrors, !g_tcpEnabled);
    }
    if (g_checkMultiAccess) {
        SendMessageW(g_checkMultiAccess, BM_SETCHECK, g_multiAccessEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(g_checkMultiAccess, !g_tcpEnabled);
    }
    if (g_checkLink) {
        SendMessageW(g_checkLink, BM_SETCHECK,
            (g_tcpEnabled && g_linkEnabled) ? BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(g_checkLink, g_tcpEnabled);
    }
}

static LRESULT CALLBACK ControlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        CreateLabel(hwnd, L"COM-порт", 16, 16, 70, 20);

        g_comboPort = CreateWindowExW(WS_EX_CLIENTEDGE, L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST,
            16, 42, 320, 300, hwnd, nullptr, nullptr, nullptr);
        SetFont(g_comboPort);

        CreateLabel(hwnd, L"Скорость порта (бод)", 16, 92, 160, 20);

        g_comboBaud = CreateWindowExW(WS_EX_CLIENTEDGE, L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST,
            16, 118, 320, 300, hwnd, nullptr, nullptr, nullptr);
        SetFont(g_comboBaud);

        for (int i = 0; i < kBaudCount; ++i) {
            wchar_t buf[32];
            wsprintfW(buf, L"%lu", kBaudRates[i]);
            SendMessageW(g_comboBaud, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(buf));
        }
        SendMessageW(g_comboBaud, CB_SETCURSEL, kDefaultBaudIndex, 0);

        wchar_t errText[64];
        wsprintfW(errText, L"Эмуляция ошибок (вероятность %d %%)", frame::ERROR_PERCENT);
        g_checkErrors = CreateWindowExW(0, L"BUTTON", errText,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
            16, 158, 330, 22, hwnd, nullptr, nullptr, nullptr);
        SetFont(g_checkErrors);
        SendMessageW(g_checkErrors, BM_SETCHECK, BST_CHECKED, 0);

        g_checkMultiAccess = CreateWindowExW(0, L"BUTTON", L"Эмуляция множественного доступа",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
            16, 184, 330, 22, hwnd, nullptr, nullptr, nullptr);
        SetFont(g_checkMultiAccess);
        SendMessageW(g_checkMultiAccess, BM_SETCHECK, BST_CHECKED, 0);

        g_checkTcp = CreateWindowExW(0, L"BUTTON", L"Алгоритм TCP",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
            16, 212, 330, 22, hwnd, nullptr, nullptr, nullptr);
        SetFont(g_checkTcp);

        g_checkLink = CreateWindowExW(0, L"BUTTON", L"Эмуляция недетерминированности СПД",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
            16, 238, 330, 22, hwnd, nullptr, nullptr, nullptr);
        SetFont(g_checkLink);

        UpdateTcpControls();
        FillPortCombo();
        return 0;
    }

    case WM_INITMENUPOPUP:
        if (lParam == 0) {
            HMENU menu = GetSystemMenu(hwnd, FALSE);
            if (menu && !g_portSelected)
                EnableMenuItem(menu, SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
        }
        break;

    case WM_COMMAND: {
        int code = HIWORD(wParam);
        HWND ctl = reinterpret_cast<HWND>(lParam);

        if (ctl == g_comboPort && code == CBN_SELCHANGE) {
            int sel = static_cast<int>(SendMessageW(g_comboPort, CB_GETCURSEL, 0, 0));
            if (sel != CB_ERR && sel < static_cast<int>(g_ports.size())) {
                int baudSel = static_cast<int>(SendMessageW(g_comboBaud, CB_GETCURSEL, 0, 0));
                if (baudSel == CB_ERR)
                    baudSel = kDefaultBaudIndex;

                const std::wstring port = g_ports[sel];
                const DWORD baud = kBaudRates[baudSel];

                if (!g_serial.open(port, baud)) {
                    std::wstring error = g_serial.lastError();
                    if (error.empty())
                        error = L"Не удалось открыть выбранный COM-порт.";
                    MessageBoxW(hwnd, error.c_str(), L"Ошибка открытия порта", MB_ICONERROR);
                    return 0;
                }

                g_currentPort = port;
                g_currentBaud = baud;
                g_receiver = frame::Receiver();
                g_pendingText.clear();
                g_txQueue.clear();
                g_tcpRxPending.clear();
                g_tcpChunks.clear();
                g_tcpChunkLoaded = false;
                g_link.clear();
                if (g_statusTcpLog)
                    SetWindowTextW(g_statusTcpLog, L"");

                g_tcp.abort();
                if (g_tcpEnabled)
                    g_tcp.listen();
                g_link.config.enabled = g_tcpEnabled && g_linkEnabled;

                // Номер порта и скорость выбираются один раз при инициализации.
                EnableWindow(g_comboPort, FALSE);
                EnableWindow(g_comboBaud, FALSE);
                g_portSelected = true;
                PumpTcpApp();
                UpdateTcpControls();
                UpdateCloseButtons();
                RefreshStatus();
            }
            return 0;
        }

        if (ctl == g_checkErrors && code == BN_CLICKED) {
            g_errorsEnabled = SendMessageW(g_checkErrors, BM_GETCHECK, 0, 0) == BST_CHECKED;
            return 0;
        }

        if (ctl == g_checkMultiAccess && code == BN_CLICKED) {
            g_multiAccessEnabled = SendMessageW(g_checkMultiAccess, BM_GETCHECK, 0, 0) == BST_CHECKED;
            RefreshStatus();
            return 0;
        }

        if (ctl == g_checkTcp && code == BN_CLICKED) {
            const bool enabled = SendMessageW(g_checkTcp, BM_GETCHECK, 0, 0) == BST_CHECKED;
            if (enabled && !g_tcpEnabled) {
                g_errorsBeforeTcp = g_errorsEnabled;
                g_multiBeforeTcp = g_multiAccessEnabled;
                g_errorsEnabled = false;
                g_multiAccessEnabled = false;
                g_tcpEnabled = true;
                g_tcpChunks.clear();
                g_tcpChunkLoaded = false;
                g_link.config.enabled = g_linkEnabled;
                if (g_statusTcpLog)
                    SetWindowTextW(g_statusTcpLog, L"");
                if (g_portSelected)
                    g_tcp.listen();
            }
            else if (!enabled && g_tcpEnabled) {
                g_tcpEnabled = false;
                g_tcp.abort();
                g_tcpRxPending.clear();
                g_tcpChunks.clear();
                g_tcpChunkLoaded = false;
                g_link.clear();
                g_link.config.enabled = false;
                g_txQueue.clear();
                if (g_session.running())
                    g_session.cancel();
                g_errorsEnabled = g_errorsBeforeTcp;
                g_multiAccessEnabled = g_multiBeforeTcp;
            }
            UpdateTcpControls();
            RefreshStatus();
            return 0;
        }

        if (ctl == g_checkLink && code == BN_CLICKED) {
            g_linkEnabled = SendMessageW(g_checkLink, BM_GETCHECK, 0, 0) == BST_CHECKED;
            g_link.config.enabled = g_tcpEnabled && g_linkEnabled;
            if (!g_linkEnabled)
                g_link.clear();
            UpdateTcpControls();
            RefreshStatus();
            return 0;
        }

        return 0;
    }

    case WM_CLOSE:
        if (!g_portSelected)
            DestroyAllWindows();
        else
            DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (hwnd == g_controlWnd) {
            g_controlWnd = nullptr;
            g_comboPort = nullptr;
            g_comboBaud = nullptr;
            g_checkErrors = nullptr;
            g_checkMultiAccess = nullptr;
            g_checkTcp = nullptr;
            g_checkLink = nullptr;
        }
        UpdateCloseButtons();
        CheckAllWindowsClosed();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static LRESULT CALLBACK InputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        CreateLabel(hwnd, L"Окно ввода", 12, 12, 80, 20);

        g_inputEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
            ES_WANTRETURN | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
            12, 40, 460, 230, hwnd, nullptr, nullptr, nullptr);
        SetFont(g_inputEdit);
        g_oldInputEditProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(g_inputEdit, GWLP_WNDPROC,
                reinterpret_cast<LONG_PTR>(InputEditProc)));
        SetFocus(g_inputEdit);
        return 0;
    }

    case WM_SETFOCUS:
        SetFocus(g_inputEdit);
        return 0;

    case WM_INITMENUPOPUP:
        if (lParam == 0) {
            HMENU menu = GetSystemMenu(hwnd, FALSE);
            if (menu && !CanCloseInput())
                EnableMenuItem(menu, SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
        }
        break;

    case WM_CLOSE:
        if (!CanCloseInput())
            return 0;
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (hwnd == g_inputWnd) g_inputWnd = nullptr;
        if (g_outputWnd && !IsLastRemaining())
            g_outputLocked = true;
        UpdateCloseButtons();
        CheckAllWindowsClosed();
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void HandleReceivedFrames(std::vector<frame::Frame> &frames)
{
    for (size_t i = 0; i < frames.size(); ++i) {

        frame::Frame raw = frames[i];
        crc::IsCorrect(frames[i]);

        frame::ErrorInfo err;
        for (size_t b = 0; b < raw.data.size(); ++b) {
            if (raw.data[b] != frames[i].data[b]) {
                uint8_t diff = raw.data[b] ^ frames[i].data[b];
                int bit = 7;
                while (bit >= 0 && !((diff >> bit) & 1)) --bit;
                err.applied = true;
                err.byteIndex = b;
                err.bitIndex = 7 - bit;
                break;
            }
        }

        if (g_statusView) {
            frame::StuffResult fixS = frame::stuff(frame::serializeBody(frames[i]));
            frame::StuffResult rawS = frame::stuff(frame::serializeBody(raw));
            AppendRxFrameView(g_statusView,
                frame::makeView(frames[i], fixS, raw, rawS, err), kRxColor);
        }

        if (g_tcpEnabled) {
            tcp::Segment segment;
            segment.sn = frames[i].sn;
            segment.an = frames[i].an;
            segment.flags = frames[i].flags;
            segment.data = frames[i].data;
            g_tcp.onSegment(segment);
        }
        else {
            std::wstring text = FromUtf8(frames[i].data);
            for (size_t k = 0; k < text.size(); ++k)
                AppendOutputChar(text[k]);
        }
    }
}

static LRESULT CALLBACK OutputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        CreateLabel(hwnd, L"Окно вывода ", 12, 12, 90, 20);

        g_outputEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
            ES_READONLY | ES_AUTOVSCROLL,
            12, 40, 460, 268, hwnd, nullptr, nullptr, nullptr);
        SetFont(g_outputEdit);
        SetTimer(hwnd, 1, 20, nullptr);   // проверка таймаута последнего кадра
        return 0;
    }

    case WM_APP_RX: {
        uint8_t byte = static_cast<uint8_t>(wParam);
        std::vector<frame::Frame> frames = g_receiver.feed(&byte, 1);
        HandleReceivedFrames(frames);
        return 0;
    }

    case WM_TIMER:
        if (wParam == 1) {
            std::vector<frame::Frame> frames = g_receiver.flush(120);
            HandleReceivedFrames(frames);
        }
        return 0;

    case WM_INITMENUPOPUP:
        if (lParam == 0) {
            HMENU menu = GetSystemMenu(hwnd, FALSE);
            if (menu && !CanCloseOutput())
                EnableMenuItem(menu, SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
        }
        break;

    case WM_CLOSE:
        if (!CanCloseOutput())
            return 0;
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, 1);
        if (hwnd == g_outputWnd) g_outputWnd = nullptr;
        if (g_inputWnd && !IsLastRemaining())
            g_inputLocked = true;
        UpdateCloseButtons();
        CheckAllWindowsClosed();
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static LRESULT CALLBACK StatusWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        RECT rc = {};
        GetClientRect(hwnd, &rc);

        g_statusTx = CreateLabel(hwnd, L"Передано байт: 0", 16, 4, 300, 18);
        g_statusTcpState = CreateLabel(hwnd, L"TCP: выключен", 310, 4,
            std::max<LONG>(90, rc.right - 326), 18);

        g_statusStarsTitle = CreateLabel(hwnd, L"Коллизии последнего кадра:",
            16, 24, 230, 18);

        g_statusStars = CreateWindowExW(0, L"STATIC", L"—",
            WS_CHILD | WS_VISIBLE | SS_LEFT,
            250, 22, rc.right - 266, 24, hwnd, nullptr, nullptr, nullptr);
        SendMessageW(g_statusStars, WM_SETFONT,
            reinterpret_cast<WPARAM>(g_boldFont ? g_boldFont : g_font), TRUE);

        g_statusTcpTitle = CreateLabel(hwnd, L"Сегменты TCP:", 16, 46, 200, 18);
        g_statusTcpLog = CreateFrameView(hwnd, 12, 66, rc.right - 24, 58, true);

        g_statusHead = CreateFrameView(hwnd, 12, 132, rc.right - 24, 26, false);
        FitFrameHeaderFont(g_statusHead, frame::fieldNames());
        AppendRichText(g_statusHead, frame::fieldNames(), {}, kTxColor, true);

        g_statusView = CreateFrameView(hwnd, 12, 160, rc.right - 24,
            std::max<LONG>(60, rc.bottom - 168), true);

        RefreshStatus();
        SetTimer(hwnd, kEngineTimer, kEngineIntervalMs, nullptr);
        return 0;
    }

    case WM_TIMER:
        if (wParam == kEngineTimer)
            EngineTick();
        return 0;

    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND child = reinterpret_cast<HWND>(lParam);
        SetBkMode(hdc, TRANSPARENT);

        if (child == g_statusStars)
            SetTextColor(hdc, g_starsColor);
        else
            SetTextColor(hdc, GetSysColor(COLOR_WINDOWTEXT));

        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
    }

    case WM_INITMENUPOPUP:
        if (lParam == 0) {
            HMENU menu = GetSystemMenu(hwnd, FALSE);
            if (menu && !g_portSelected)
                EnableMenuItem(menu, SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
        }
        break;

    case WM_CLOSE:
        if (!g_portSelected)
            return 0;
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kEngineTimer);
        if (hwnd == g_statusWnd) g_statusWnd = nullptr;
        g_statusTx = nullptr;
        g_statusState = nullptr;
        g_statusStarsTitle = nullptr;
        g_statusStars = nullptr;
        g_statusCounters = nullptr;
        g_statusHead = nullptr;
        g_statusView = nullptr;
        g_statusTcpTitle = nullptr;
        g_statusTcpState = nullptr;
        g_statusTcpLog = nullptr;
        g_pendingViews.clear();
        g_frameRanges.clear();
        g_pendingFrameMarks.clear();
        UpdateCloseButtons();
        CheckAllWindowsClosed();
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static bool RegisterClasses(HINSTANCE inst)
{
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.hIcon = LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.style = CS_HREDRAW | CS_VREDRAW;

    wc.lpfnWndProc = ControlWndProc;
    wc.lpszClassName = kControlClass;
    if (!RegisterClassExW(&wc))
        return false;

    wc.lpfnWndProc = InputWndProc;
    wc.lpszClassName = kInputClass;
    if (!RegisterClassExW(&wc))
        return false;

    wc.lpfnWndProc = OutputWndProc;
    wc.lpszClassName = kOutputClass;
    if (!RegisterClassExW(&wc))
        return false;

    wc.lpfnWndProc = StatusWndProc;
    wc.lpszClassName = kStatusClass;
    if (!RegisterClassExW(&wc))
        return false;

    return true;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow)
{
    g_font = reinterpret_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

    LOGFONTW lf = {};
    if (GetObjectW(g_font, sizeof(lf), &lf)) {
        lf.lfWeight = FW_BOLD;
        lf.lfHeight = -18;
        lstrcpynW(lf.lfFaceName, L"Consolas", LF_FACESIZE);
        g_boldFont = CreateFontIndirectW(&lf);
    }
    if (!g_boldFont)
        g_boldFont = g_font;

    if (!LoadLibraryW(L"Msftedit.dll")) {
        MessageBoxW(nullptr, L"Не удалось загрузить Msftedit.dll.", L"Ошибка", MB_ICONERROR);
        return 1;
    }

    if (!RegisterClasses(hInstance)) {
        MessageBoxW(nullptr, L"Не удалось зарегистрировать классы окон.", L"Ошибка", MB_ICONERROR);
        return 1;
    }

    g_session.setSend([](const uint8_t *data, size_t size) {
        return g_serial.sendBytes(data, size);
        });
    g_session.setOnState([](channel::State state) {
        OnChannelState(state);
        });
    g_session.setOnCollision([](int byteIndex, int attempt) {
        OnChannelCollision(byteIndex, attempt);
        });
    g_session.setOnBackoff([](int delayMs) {
        OnChannelBackoff(delayMs);
        });

    g_tcp.onOutgoing = [](const tcp::Segment& segment) {
        SendTcpSegment(segment);
        };
    g_tcp.onDeliver = [](const uint8_t *data, size_t size) {
        AppendTcpData(data, size);
        };
    g_tcp.onError = []() {
        // Аварийный обрыв (исчерпаны повторы, сброс пиром, FIN_WAIT_2):
        // текущий кусок не потерян и будет передан заново в новом соединении.
        g_tcpChunkLoaded = false;
        };

    g_tcp.onState = [](tcp::State state) {
        UpdateTcpControls();
        RefreshStatus();

        if (!g_tcpEnabled)
            return;

        // Пассивная сторона получила FIN: завершаем свою сторону,
        // чтобы автоматически вернуться в LISTEN.
        if (state == tcp::State::CloseWait) {
            g_tcp.close();
            return;
        }

        // Если удалённая сторона закрыла соединение, пока наш кусок уже
        // был загружен и успешно подтверждён, снимаем его с очереди здесь.
        if (state == tcp::State::Closed && g_tcpChunkLoaded && g_tcp.txIdle()) {
            if (!g_tcpChunks.empty())
                g_tcpChunks.pop_front();
            g_tcpChunkLoaded = false;
        }

        PumpTcpApp();
        };
    g_tcp.onLog = [](const tcp::Segment& segment, bool tx) {
        if (tx)
            AppendTcpLog(tcp::format(segment));
        };
    g_link.onTaggedEvent = [](linkemu::Event event, size_t, linkemu::Tag tag) {
        MarkFrame(tag, event == linkemu::Event::Lost
            ? RGB(200, 0, 0)
            : RGB(160, 0, 160));
        };

    int x = 40;
    const DWORD WindowStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    g_controlWnd = CreateWindowExW(0, kControlClass, L"Управление",
        WindowStyle, x, 60, 370, 300,
        nullptr, nullptr, hInstance, nullptr);
    g_inputWnd = CreateWindowExW(0, kInputClass, L"Ввод сообщений",
        WindowStyle, x + 420, 60, 500, 330,
        nullptr, nullptr, hInstance, nullptr);
    g_outputWnd = CreateWindowExW(0, kOutputClass, L"Вывод сообщений",
        WindowStyle, x + 420, 410, 500, 370,
        nullptr, nullptr, hInstance, nullptr);
    const int screenW = GetSystemMetrics(SM_CXSCREEN);
    RECT work = { 0, 0, screenW, GetSystemMetrics(SM_CYSCREEN) };
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);

    // Широкое окно состояния — внизу, как в предыдущих лабораторных.
    int statusX = x;
    int statusY = 790;
    int statusW = screenW - 80;
    int statusH = work.bottom - statusY - 20;
    if (statusH < 200) {
        statusY = 610;
        statusW = 420;
        statusH = 290;
    }

    g_statusWnd = CreateWindowExW(0, kStatusClass, L"Состояние",
        WindowStyle, statusX, statusY, statusW, statusH,
        nullptr, nullptr, hInstance, nullptr);

    if (!g_controlWnd || !g_inputWnd || !g_outputWnd || !g_statusWnd) {
        MessageBoxW(nullptr, L"Не удалось создать окна.", L"Ошибка", MB_ICONERROR);
        return 1;
    }

    UpdateCloseButtons();
    UpdateTcpControls();

    g_serial.setRxCallback([](uint8_t b) {
        if (g_outputWnd)
            PostMessageW(g_outputWnd, WM_APP_RX, static_cast<WPARAM>(b), 0);
        });

    ShowWindow(g_controlWnd, nCmdShow);
    UpdateWindow(g_controlWnd);
    ShowWindow(g_inputWnd, nCmdShow);
    UpdateWindow(g_inputWnd);
    ShowWindow(g_outputWnd, nCmdShow);
    UpdateWindow(g_outputWnd);
    ShowWindow(g_statusWnd, nCmdShow);
    UpdateWindow(g_statusWnd);

    SetForegroundWindow(g_inputWnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_tcp.abort();
    g_link.clear();
    g_tcpRxPending.clear();
    g_tcpChunks.clear();
    g_tcpChunkLoaded = false;
    g_session.cancel();
    g_serial.close();

    if (g_boldFont && g_boldFont != g_font)
        DeleteObject(g_boldFont);

    return static_cast<int>(msg.wParam);
}
