#include "pgclip_editor_view.h"
#include "pgclip_cids.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cwchar>

#if defined(_WIN32)
#include <windows.h>
#include "public.sdk/source/vst/vsteditcontroller.h"

namespace {
constexpr wchar_t kWindowClass[] = L"PGClipGainProEditorWindow";
constexpr int kCaptureButtonId = 1001;
constexpr UINT_PTR kMeterTimerId = 1;
constexpr UINT kMeterRefreshMs = 33;

struct EditorState {
    Steinberg::Vst::EditControllerEx1* controller{nullptr};
    std::array<float, 96> history{};
    std::array<float, 32> capturedWaveform{};
    std::size_t writeIndex{0};
    double captureState{0.0};
    double durationSeconds{0.0};
    double judgeApproval{0.5};
    bool captureEnabled{false};
};

void drawText(HDC dc, int x, int y, const wchar_t* value, int length,
              COLORREF color, int height = 18, int weight = FW_NORMAL) {
    SetTextColor(dc, color);
    HFONT font = CreateFontW(height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HGDIOBJ old = SelectObject(dc, font);
    TextOutW(dc, x, y, value, length);
    SelectObject(dc, old);
    DeleteObject(font);
}

LRESULT CALLBACK editorWindowProc(HWND window, UINT message,
                                  WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<EditorState*>(
        GetWindowLongPtrW(window, GWLP_USERDATA));

    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* initial = new EditorState{};
        initial->controller = static_cast<Steinberg::Vst::EditControllerEx1*>(
            reinterpret_cast<Steinberg::Vst::IEditController*>(
                create->lpCreateParams));
        if (initial->controller != nullptr) {
            initial->captureEnabled =
                initial->controller->getParamNormalized(
                    Steinberg::Vst::kCaptureEnableParameterId) >= 0.5;
        }
        SetWindowLongPtrW(window, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(initial));
        return DefWindowProcW(window, message, wParam, lParam);
    }

    if (message == WM_CREATE) {
        SetTimer(window, kMeterTimerId, kMeterRefreshMs, nullptr);
        CreateWindowExW(0, L"BUTTON", L"START CAPTURE",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            30, 150, 190, 40, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCaptureButtonId)),
            GetModuleHandleW(nullptr), nullptr);
        return 0;
    }

    // The graph is painted from a back buffer. Suppress the default
    // background erase, which otherwise clears the invalidated graph area
    // before every timer-driven paint and causes visible flicker.
    if (message == WM_ERASEBKGND) {
        return 1;
    }

    if (message == WM_TIMER && wParam == kMeterTimerId && state != nullptr) {
        const double level = state->controller != nullptr
            ? state->controller->getParamNormalized(
                Steinberg::Vst::kInputLevelParameterId) : 0.0;
        state->history[state->writeIndex] =
            static_cast<float>(std::clamp(level, 0.0, 1.0));
        state->writeIndex = (state->writeIndex + 1) % state->history.size();
        if (state->controller != nullptr) {
            state->captureState = state->controller->getParamNormalized(
                Steinberg::Vst::kCaptureStateParameterId);
            state->durationSeconds = 240.0 * state->controller->getParamNormalized(
                Steinberg::Vst::kCaptureDurationParameterId);
            state->judgeApproval = state->controller->getParamNormalized(
                Steinberg::Vst::kJudgeApprovalParameterId);
            for (std::size_t bin = 0; bin < state->capturedWaveform.size(); ++bin) {
                state->capturedWaveform[bin] = static_cast<float>(
                    std::clamp(state->controller->getParamNormalized(
                        Steinberg::Vst::kCaptureWaveformFirstParameterId +
                        static_cast<Steinberg::Vst::ParamID>(bin)), 0.0, 1.0));
            }
            const bool armed = state->captureState >= 0.25 &&
                               state->captureState < 0.45;
            const bool busy = state->captureState >= 0.45 &&
                              state->captureState < 0.85;
            state->captureEnabled = armed;
            HWND captureButton = GetDlgItem(window, kCaptureButtonId);
            SetWindowTextW(captureButton,
                armed ? L"STOP & ANALYZE" :
                (busy ? L"ANALYZING..." :
                 (state->captureState >= 0.10 && state->captureState < 0.25
                    ? L"PREPARING..." : L"START CAPTURE")));
            EnableWindow(captureButton, !busy &&
                !(state->captureState >= 0.10 && state->captureState < 0.25));
        }
        const RECT graphDirty{30, 210, 690, 300};
        InvalidateRect(window, &graphDirty, FALSE);
        return 0;
    }

    if (message == WM_COMMAND && LOWORD(wParam) == kCaptureButtonId &&
        HIWORD(wParam) == BN_CLICKED) {
        if (state != nullptr && state->controller != nullptr) {
            const auto id = Steinberg::Vst::kCaptureEnableParameterId;
            const double next = state->captureEnabled ? 0.0 : 1.0;

            // A VST3 controller value change alone is local to the editor.
            // The host must be notified through the edit gesture so it can
            // forward the parameter change to the audio processor.
            state->controller->beginEdit(id);
            state->controller->setParamNormalized(id, next);
            const auto editAccepted = state->controller->performEdit(id, next);
            state->controller->endEdit(id);

            if (editAccepted == Steinberg::kResultTrue ||
                editAccepted == Steinberg::kResultOk) {
                state->captureEnabled = next >= 0.5;
                SetWindowTextW(GetDlgItem(window, kCaptureButtonId),
                    state->captureEnabled
                        ? L"STOP & ANALYZE" : L"START CAPTURE");
            }
        }
        return 0;
    }

    if (message == WM_PAINT) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        RECT bounds{};
        GetClientRect(window, &bounds);
        HBRUSH background = CreateSolidBrush(RGB(16, 18, 22));
        FillRect(dc, &bounds, background);
        DeleteObject(background);

        drawText(dc, 30, 28, L"PG CLIP GAIN PRO", 16,
                 RGB(238, 241, 246), 30, FW_BOLD);
        drawText(dc, 32, 82, L"INTELLIGENT CLIP GAIN", 21,
                 RGB(90, 166, 255), 18, FW_SEMIBOLD);
        drawText(dc, 32, 112, L"Capture a vocal passage to analyze its gain curve.",
                 50, RGB(180, 187, 198));

        RECT graph{30, 210, bounds.right - 30, 300};
        const int graphWidth = graph.right - graph.left;
        const int graphHeight = graph.bottom - graph.top;
        HDC graphDc = CreateCompatibleDC(dc);
        HBITMAP graphBitmap = CreateCompatibleBitmap(dc, graphWidth, graphHeight);
        HGDIOBJ oldBitmap = SelectObject(graphDc, graphBitmap);

        RECT localGraph{0, 0, graphWidth, graphHeight};
        HBRUSH graphBg = CreateSolidBrush(RGB(10, 12, 16));
        FillRect(graphDc, &localGraph, graphBg);
        DeleteObject(graphBg);

        HPEN gridPen = CreatePen(PS_SOLID, 1, RGB(39, 45, 55));
        HGDIOBJ oldPen = SelectObject(graphDc, gridPen);
        for (int i = 1; i < 4; ++i) {
            const int y = graphHeight * i / 4;
            MoveToEx(graphDc, 0, y, nullptr);
            LineTo(graphDc, graphWidth, y);
        }
        for (int i = 1; i < 12; ++i) {
            const int x = graphWidth * i / 12;
            MoveToEx(graphDc, x, 0, nullptr);
            LineTo(graphDc, x, graphHeight);
        }
        SelectObject(graphDc, oldPen);
        DeleteObject(gridPen);

        if (state != nullptr) {
            HPEN centerPen = CreatePen(PS_SOLID, 1, RGB(48, 58, 72));
            oldPen = SelectObject(graphDc, centerPen);
            const int centerY = graphHeight / 2;
            MoveToEx(graphDc, 0, centerY, nullptr);
            LineTo(graphDc, graphWidth, centerY);
            SelectObject(graphDc, oldPen);
            DeleteObject(centerPen);

            HPEN wavePen = CreatePen(PS_SOLID, 3, RGB(73, 170, 255));
            oldPen = SelectObject(graphDc, wavePen);
            const int count = static_cast<int>(state->capturedWaveform.size());
            for (int i = 0; i < count; ++i) {
                const int x = (i * 2 + 1) * graphWidth / (count * 2);
                const int halfHeight = static_cast<int>(
                    state->capturedWaveform[static_cast<std::size_t>(i)] *
                    (graphHeight * 0.46));
                MoveToEx(graphDc, x, centerY - halfHeight, nullptr);
                LineTo(graphDc, x, centerY + halfHeight);
            }
            SelectObject(graphDc, oldPen);
            DeleteObject(wavePen);
        }

        BitBlt(dc, graph.left, graph.top, graphWidth, graphHeight,
               graphDc, 0, 0, SRCCOPY);
        SelectObject(graphDc, oldBitmap);
        DeleteObject(graphBitmap);
        DeleteDC(graphDc);

        drawText(dc, 32, 188, L"CAPTURED AUDIO WAVEFORM", 23,
                 RGB(180, 187, 198), 14, FW_SEMIBOLD);
        if (state != nullptr) {
            const wchar_t* status = L"READY - PRESS START CAPTURE";
            if (state->captureState >= 0.10 && state->captureState < 0.25)
                status = L"PREPARING CAPTURE...";
            else if (state->captureState >= 0.25 && state->captureState < 0.45)
                status = L"ARMED - PLAY THE VOCAL";
            else if (state->captureState >= 0.45 && state->captureState < 0.85)
                status = L"STOPPING / ANALYZING...";
            else if (state->captureState >= 0.85 && state->captureState < 0.95)
                status = L"CAPTURE STORED";
            else if (state->captureState >= 0.95)
                status = L"CAPTURE REJECTED - CHECK TRANSPORT";
            drawText(dc, 32, 316, status,
                     static_cast<int>(std::wcslen(status)),
                     state->captureState >= 0.95 ? RGB(255, 135, 135)
                                                 : RGB(210, 216, 226));
            wchar_t summary[96]{};
            const wchar_t* judge = state->judgeApproval > 0.9
                ? L"APPROVED" : (state->judgeApproval < 0.1
                    ? L"REJECTED" : L"PENDING");
            std::swprintf(summary, 96, L"Captured: %.1f s   |   Five judges: %ls",
                          state->durationSeconds, judge);
            drawText(dc, 32, 342, summary,
                     static_cast<int>(std::wcslen(summary)), RGB(150, 158, 171));
        } else {
            drawText(dc, 32, 316, L"READY - PRESS START CAPTURE", 27,
                     RGB(210, 216, 226));
            drawText(dc, 32, 342, L"Offline analysis  |  Natural dynamics", 37,
                     RGB(150, 158, 171));
        }
        EndPaint(window, &paint);
        return 0;
    }

    if (message == WM_NCDESTROY) {
        KillTimer(window, kMeterTimerId);
        delete state;
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
    }
    return DefWindowProcW(window, message, wParam, lParam);
}
} // namespace
#endif

namespace Steinberg {
namespace Vst {

PGClipGainEditorView::PGClipGainEditorView(IEditController* controller)
: CPluginView(new ViewRect(0, 0, 720, 390)), controller_(controller) {}

PGClipGainEditorView::~PGClipGainEditorView() {
    removed();
}

tresult PLUGIN_API PGClipGainEditorView::isPlatformTypeSupported(FIDString type) {
#if defined(_WIN32)
    return type != nullptr && std::strcmp(type, kPlatformTypeHWND) == 0
        ? kResultTrue : kResultFalse;
#else
    (void)type;
    return kResultFalse;
#endif
}

tresult PLUGIN_API PGClipGainEditorView::attached(void* parent, FIDString type) {
#if defined(_WIN32)
    if (parent == nullptr || isPlatformTypeSupported(type) != kResultTrue)
        return kResultFalse;
    systemWindow = parent;
    attachedToParent();
    return editorWindow_ != nullptr ? kResultOk : kResultFalse;
#else
    (void)parent;
    (void)type;
    return kResultFalse;
#endif
}

tresult PLUGIN_API PGClipGainEditorView::removed() {
    removedFromParent();
    systemWindow = nullptr;
    return kResultOk;
}

void PGClipGainEditorView::attachedToParent() {
#if defined(_WIN32)
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = editorWindowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kWindowClass;
    if (RegisterClassExW(&windowClass) == 0 &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        editorWindow_ = nullptr;
        return;
    }

    HWND parent = static_cast<HWND>(systemWindow);
    if (parent != nullptr) {
        editorWindow_ = CreateWindowExW(
            0, kWindowClass, L"PG Clip Gain Pro",
            WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
            0, 0, 720, 390, parent, nullptr,
            GetModuleHandleW(nullptr), controller_);
    }
#endif
}

void PGClipGainEditorView::removedFromParent() {
#if defined(_WIN32)
    HWND child = static_cast<HWND>(editorWindow_);
    if (child != nullptr && IsWindow(child)) DestroyWindow(child);
#endif
    editorWindow_ = nullptr;
}

} // namespace Steinberg
} // namespace Vst
