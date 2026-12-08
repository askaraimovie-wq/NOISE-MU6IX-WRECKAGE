#ifdef _WIN32
#include "wreckage_view_win.h"
#include "wreckage_uids.h"
#include "version.h"
#include "wreckage_dsp.h"
#include <windowsx.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace NoiseMu6ix {

#if WRECKAGE_CREATOR
static const wchar_t* kWndClassName = L"NoiseMu6ixWreckageD2DViewClass_v116_Creator";
#else
static const wchar_t* kWndClassName = L"NoiseMu6ixWreckageD2DViewClass_v116_Player";
#endif

static int zoomIndexToPixels(int zIdx) {
    if (zIdx <= 0) return 540; // 75%
    if (zIdx == 1) return 720; // 100% (Default)
    return 900;                // 125%
}

static bool isPresetExtW(const std::filesystem::path& p) {
    std::wstring ext = p.extension().wstring();
    for (auto& ch : ext) ch = static_cast<wchar_t>(towlower(ch));
    return ext == L".rkg" || ext == L".nm6";
}

class WreckageOleDropTarget : public IDropTarget {
public:
    explicit WreckageOleDropTarget(WreckageWinView* owner) : owner_(owner) {}
    void detachOwner() { owner_ = nullptr; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppvObject = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refCount_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = static_cast<ULONG>(InterlockedDecrement(&refCount_));
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD /*grfKeyState*/, POINTL pt, DWORD* pdwEffect) override {
        canDrop_ = false;
        if (pDataObj) {
            FORMATETC fmt{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
            if (pDataObj->QueryGetData(&fmt) == S_OK) canDrop_ = true;
        }
        if (pdwEffect) *pdwEffect = canDrop_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        if (canDrop_ && owner_) owner_->onOleDragOver(pt.x, pt.y);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD /*grfKeyState*/, POINTL pt, DWORD* pdwEffect) override {
        if (pdwEffect) *pdwEffect = canDrop_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        if (canDrop_ && owner_) owner_->onOleDragOver(pt.x, pt.y);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        canDrop_ = false;
        if (owner_) owner_->onOleDragLeave();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD /*grfKeyState*/, POINTL pt, DWORD* pdwEffect) override {
        bool dropped = false;
        if (pDataObj && owner_) {
            FORMATETC fmt{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
            STGMEDIUM stg{};
            if (SUCCEEDED(pDataObj->GetData(&fmt, &stg))) {
                if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal) {
                    HDROP hDrop = reinterpret_cast<HDROP>(stg.hGlobal);
                    UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                    std::vector<std::wstring> paths;
                    paths.reserve(count);
                    for (UINT i = 0; i < count; ++i) {
                        UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                        if (len == 0) continue;
                        std::wstring path(len, L'\0');
                        DragQueryFileW(hDrop, i, &path[0], len + 1);
                        paths.push_back(std::move(path));
                    }
                    if (!paths.empty()) {
                        owner_->onDropFilePaths(paths, pt.x, pt.y);
                        dropped = true;
                    }
                }
                ReleaseStgMedium(&stg);
            }
        }
        canDrop_ = false;
        if (owner_) owner_->onOleDragLeave();
        if (pdwEffect) *pdwEffect = dropped ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }

private:
    LONG refCount_ = 1;
    WreckageWinView* owner_ = nullptr;
    bool canDrop_ = false;
};

static HINSTANCE getPluginModuleHandle() {
    HINSTANCE hInst = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&getPluginModuleHandle),
            &hInst)) {
        hInst = GetModuleHandleW(nullptr);
    }
    return hInst;
}

struct ComApartmentGuard {
    HRESULT hr;
    ComApartmentGuard() { hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); }
    ~ComApartmentGuard() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

static std::wstring toWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring out(static_cast<size_t>(std::max(0, n - 1)), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &out[0], n);
    return out;
}

static std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(std::max(0, n - 1)), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &out[0], n, nullptr, nullptr);
    return out;
}

static std::wstring midiNoteName(int note) {
    static const wchar_t* kNames[12] = { L"C", L"C#", L"D", L"D#", L"E", L"F", L"F#", L"G", L"G#", L"A", L"A#", L"B" };
    int n = std::clamp(note, 0, 127);
    int oct = (n / 12) - 1;
    return std::wstring(kNames[n % 12]) + std::to_wstring(oct);
}

static void formatDbLabel(wchar_t* dst, size_t cap, float db) {
    if (db <= -59.0f) swprintf(dst, cap, L"-inf dB");
    else if (std::fabs(db) < 0.05f) swprintf(dst, cap, L"0.0 dB");
    else swprintf(dst, cap, L"%+.1f dB", db);
}

static void formatSignedVal(wchar_t* dst, size_t cap, float val, const wchar_t* unit) {
    if (std::fabs(val) < 0.05f) swprintf(dst, cap, L"0.0 %s", unit);
    else swprintf(dst, cap, L"%+.1f %s", val, unit);
}

static void formatSignedPct(wchar_t* dst, size_t cap, int pct) {
    if (pct == 0) swprintf(dst, cap, L"0%%");
    else swprintf(dst, cap, L"%+d%%", pct);
}

static void formatDecayLabel(wchar_t* dst, size_t cap, float norm01) {
    if (norm01 >= 0.99f) swprintf(dst, cap, L"FULL");
    else swprintf(dst, cap, L"%.0f ms", decayNormToMs(norm01));
}

static void formatReleaseLabel(wchar_t* dst, size_t cap, float norm01) {
    if (norm01 >= 0.99f) swprintf(dst, cap, L"FULL");
    else swprintf(dst, cap, L"%.0f ms", releaseNormToMs(norm01));
}

static bool hasExtCI(const std::filesystem::path& p, const wchar_t* targetLower) {
    std::wstring ext = p.extension().wstring();
    for (auto& ch : ext) ch = static_cast<wchar_t>(towlower(ch));
    return ext == targetLower;
}

static uint32_t contrastText(uint32_t bgRgb) {
    int r = (bgRgb >> 16) & 0xFF;
    int g = (bgRgb >> 8)  & 0xFF;
    int b = bgRgb & 0xFF;
    int lum = (r * 299 + g * 587 + b * 114) / 1000;
    return (lum > 140) ? 0x181C22u : 0xFFFFFFu;
}

WreckageWinView::WreckageWinView(WreckageController* controller)
    : CPluginView(nullptr), controller_(controller) {
    int zIdx = 1;
    if (controller_) {
        zIdx = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamUiZoom) * 2.0)), 0, 2);
    }
    int px = zoomIndexToPixels(zIdx);
    uiScale_ = static_cast<float>(px) / static_cast<float>(kBaseUiSize);
    ViewRect r(0, 0, px, px);
    setRect(r);
}

WreckageWinView::~WreckageWinView() {
    for (auto& kv : textFormats_) {
        if (kv.second) kv.second->Release();
    }
    textFormats_.clear();
    discardDeviceResources();
    if (dwFactory_) { dwFactory_->Release(); dwFactory_ = nullptr; }
    if (d2dFactory_) { d2dFactory_->Release(); d2dFactory_ = nullptr; }
}

tresult PLUGIN_API WreckageWinView::isPlatformTypeSupported(FIDString type) {
    return (type && strcmp(type, kPlatformTypeHWND) == 0) ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API WreckageWinView::attached(void* parent, FIDString type) {
    if (!parent || isPlatformTypeSupported(type) != kResultTrue) return kResultFalse;

    HINSTANCE hInst = getPluginModuleHandle();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = &WreckageWinView::wndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kWndClassName;
    RegisterClassExW(&wc);

    int px = std::max(200, getRect().getWidth());
    RECT parentRc{};
    if (GetClientRect(static_cast<HWND>(parent), &parentRc)) {
        int pw = parentRc.right - parentRc.left;
        int ph = parentRc.bottom - parentRc.top;
        if (pw >= 200 && ph >= 200) px = std::min(pw, ph);
    }
    uiScale_ = static_cast<float>(px) / static_cast<float>(kBaseUiSize);
    ViewRect r(0, 0, px, px);
    setRect(r);

    hwnd_ = CreateWindowExW(
        0, kWndClassName, L"WRECKAGE",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
        0, 0, px, px,
        static_cast<HWND>(parent), nullptr, hInst, this);

    if (!hwnd_) return kResultFalse;

    HRESULT hrOle = OleInitialize(nullptr);
    oleInitOk_ = (hrOle == S_OK || hrOle == S_FALSE);
    dropTarget_ = new WreckageOleDropTarget(this);
    if (FAILED(RegisterDragDrop(hwnd_, dropTarget_))) {
        dropTarget_->detachOwner();
        dropTarget_->Release();
        dropTarget_ = nullptr;
        DragAcceptFiles(hwnd_, TRUE);
    }

    if (!d2dFactory_) D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2dFactory_);
    if (!dwFactory_) DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&dwFactory_));
    createDeviceResources();

    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
    if (controller_) controller_->uiRequestFullSync();
    SetTimer(hwnd_, 1, 30, nullptr);
    return CPluginView::attached(parent, type);
}

tresult PLUGIN_API WreckageWinView::removed() {
    cancelInlineRename();
    if (hwnd_) {
        KillTimer(hwnd_, 1);
        if (dropTarget_) {
            RevokeDragDrop(hwnd_);
            dropTarget_->detachOwner();
            dropTarget_->Release();
            dropTarget_ = nullptr;
        } else {
            DragAcceptFiles(hwnd_, FALSE);
        }
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
        discardDeviceResources();
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (oleInitOk_) {
        OleUninitialize();
        oleInitOk_ = false;
    }
    return CPluginView::removed();
}

tresult PLUGIN_API WreckageWinView::onSize(ViewRect* newSize) {
    if (!newSize) return kInvalidArgument;
    CPluginView::onSize(newSize);
    int w = std::max(200, newSize->getWidth());
    int h = std::max(200, newSize->getHeight());
    uiScale_ = static_cast<float>(std::min(w, h)) / static_cast<float>(kBaseUiSize);
    if (hwnd_) {
        SetWindowPos(hwnd_, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER);
        if (rt_) rt_->Resize(D2D1::SizeU(static_cast<UINT32>(w), static_cast<UINT32>(h)));
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return kResultOk;
}

bool WreckageWinView::isNotePhysicallyDown(int midiNote) const {
    if (midiNote < 0 || midiNote >= 128) return false;
    if (activePressedNote_ >= 0 && midiNote == activePressedNote_) return true;
    return controller_ && (controller_->isMidiNoteLive(midiNote) || controller_->isNotePulsing(midiNote));
}

void WreckageWinView::createDeviceResources() {
    if (!rt_ && d2dFactory_ && hwnd_) {
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        UINT32 w = static_cast<UINT32>(std::max<LONG>(1, rc.right - rc.left));
        UINT32 h = static_cast<UINT32>(std::max<LONG>(1, rc.bottom - rc.top));
        D2D1_SIZE_U sz = D2D1::SizeU(w, h);
        D2D1_PIXEL_FORMAT pxFmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps = D2D1::HwndRenderTargetProperties(hwnd_, sz, D2D1_PRESENT_OPTIONS_NONE);

        HRESULT hr = d2dFactory_->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, pxFmt),
            hwndProps, &rt_);
        if (FAILED(hr) || !rt_) {
            hr = d2dFactory_->CreateHwndRenderTarget(
                D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, pxFmt),
                hwndProps, &rt_);
        }
        if (SUCCEEDED(hr) && rt_) {
            rt_->SetDpi(96.0f, 96.0f);
            rt_->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Black), &brush_);
        }
    }
}

void WreckageWinView::discardDeviceResources() {
    if (brush_) { brush_->Release(); brush_ = nullptr; }
    if (rt_) { rt_->Release(); rt_ = nullptr; }
}

D2D1_COLOR_F WreckageWinView::toD2D(uint32_t rgb, float alpha) const {
    return D2D1::ColorF(
        ((rgb >> 16) & 0xFF) / 255.0f,
        ((rgb >> 8)  & 0xFF) / 255.0f,
        (rgb & 0xFF)         / 255.0f,
        alpha);
}

void WreckageWinView::drawText(const wchar_t* text, float x, float y, float w, float h,
                               uint32_t rgb, float sizePt, bool bold, DWRITE_TEXT_ALIGNMENT align) {
    if (!rt_ || !dwFactory_ || !brush_ || !text) return;
    uint32_t szKey = static_cast<uint32_t>(std::round(sizePt * 10.0f));
    uint32_t key = (szKey << 4) | (bold ? 8u : 0u) | (static_cast<uint32_t>(align) & 7u);
    IDWriteTextFormat* fmt = nullptr;
    auto it = textFormats_.find(key);
    if (it != textFormats_.end()) {
        fmt = it->second;
    } else {
        if (SUCCEEDED(dwFactory_->CreateTextFormat(
                L"Segoe UI", nullptr,
                bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                sizePt, L"en-us", &fmt))) {
            fmt->SetTextAlignment(align);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            textFormats_[key] = fmt;
        }
    }
    if (fmt) {
        brush_->SetColor(toD2D(rgb));
        rt_->DrawTextW(text, static_cast<UINT32>(wcslen(text)), fmt, D2D1::RectF(x, y, x + w, y + h), brush_);
    }
}

void WreckageWinView::drawFader(float x, float y, float w, float h, float val01, const wchar_t* label,
                                const wchar_t* valStr, const ThemePalette& th, bool accentFill, bool enabled) {
    val01 = std::clamp(val01, 0.0f, 1.0f);
    drawText(label, x, y - 16.0f, w * 0.66f, 15.0f, enabled ? th.textPrimary : th.textMuted, 9.2f, true, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (valStr && valStr[0] != 0) {
        drawText(valStr, x + w * 0.56f, y - 16.0f, w * 0.44f, 15.0f, enabled ? th.accent : th.textMuted, 9.2f, true, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    brush_->SetColor(toD2D(th.faderTrack));
    rt_->FillRectangle(D2D1::RectF(x, y, x + w, y + h), brush_);
    brush_->SetColor(toD2D(enabled ? (accentFill ? th.accent : th.faderFill) : th.textMuted));
    rt_->FillRectangle(D2D1::RectF(x, y, x + w * val01, y + h), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(x, y, x + w, y + h), brush_, 1.3f);

    float tx = x + (w - 9.0f) * val01;
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(tx, y - 2.5f, tx + 9.0f, y + h + 2.5f), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(tx, y - 2.5f, tx + 9.0f, y + h + 2.5f), brush_, 1.5f);
}

void WreckageWinView::paint() {
    createDeviceResources();
    if (!rt_ || !brush_ || !controller_) return;

    int thIdx = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamThemeIndex) * 9.0)), 0, kNumThemes - 1);
    const ThemePalette& th = kThemes[thIdx];

    rt_->BeginDraw();
    rt_->SetTransform(D2D1::Matrix3x2F::Scale(uiScale_, uiScale_));
    rt_->Clear(toD2D(th.bg));

    drawHeader(th);
    drawTabs(th);

    if (activeTab_ == 0) drawSourceTab(th);
    else if (activeTab_ == 1) drawStageTab(th);
    else if (activeTab_ == 2) drawPerformTab(th);
    else drawMasterFxTab(th);

    drawPunishAndKeyboard(th);
    if (browserOpen_) drawPresetDropdown(th);
    if (settingsOpen_) drawSettingsOverlay(th);

    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(1.0f, 1.0f, kBaseUiSize - 1.0f, kBaseUiSize - 1.0f), brush_, 2.0f);

    HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) discardDeviceResources();
}

void WreckageWinView::drawHeader(const ThemePalette& th) {
    brush_->SetColor(toD2D(th.headerBg));
    rt_->FillRectangle(D2D1::RectF(0, 0, 840, 68), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawLine(D2D1::Point2F(0, 68), D2D1::Point2F(840, 68), brush_, 1.6f);

    // N6 Logo Box + WRECKAGE v1.1.2
    brush_->SetColor(toD2D(th.border));
    rt_->FillRectangle(D2D1::RectF(14, 14, 52, 54), brush_);
    brush_->SetColor(toD2D(th.accent));
    rt_->DrawRectangle(D2D1::RectF(14, 14, 52, 54), brush_, 1.5f);
    drawText(L"N6", 14, 14, 38, 40, contrastText(th.border), 16.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    drawText(L"WRECKAGE", 58, 12, 166, 44, th.textPrimary, 30.0f, true);
    drawText(L"v" WRECKAGE_VERSION_STR, 222, 34, 46, 18, th.textPrimary, 9.5f, true);

    // Cascading Preset Box with left down-arrow (272..486) + right < > buttons (486..530)
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(272, 12, 530, 56), brush_);
    brush_->SetColor(toD2D(browserOpen_ ? th.accent : th.border));
    rt_->DrawRectangle(D2D1::RectF(272, 12, 530, 56), brush_, 1.5f);
    // Down arrow on left corner
    brush_->SetColor(toD2D(th.accent));
    rt_->DrawLine(D2D1::Point2F(282, 31), D2D1::Point2F(288, 38), brush_, 2.2f);
    rt_->DrawLine(D2D1::Point2F(294, 31), D2D1::Point2F(288, 38), brush_, 2.2f);
    rt_->DrawLine(D2D1::Point2F(282, 31), D2D1::Point2F(294, 31), brush_, 1.8f);
    drawText(toWide(controller_->activePresetName()).c_str(), 298, 12, 186, 44, th.textPrimary, 12.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    brush_->SetColor(toD2D(th.border));
    rt_->DrawLine(D2D1::Point2F(486, 12), D2D1::Point2F(486, 56), brush_, 1.1f);
    rt_->DrawLine(D2D1::Point2F(508, 12), D2D1::Point2F(508, 56), brush_, 1.1f);
    drawText(L"<", 486, 12, 22, 44, th.textPrimary, 12.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    drawText(L">", 508, 12, 22, 44, th.textPrimary, 12.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

#if WRECKAGE_CREATOR
    // Save Icon (536..576) - Creator Edition only
    bool savedFlash = controller_->saveFlashTicks() > 0;
    brush_->SetColor(toD2D(savedFlash ? 0x28CD41 : th.panelBg));
    rt_->FillRectangle(D2D1::RectF(536, 12, 576, 56), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(536, 12, 576, 56), brush_, 1.5f);
    uint32_t icoCol = savedFlash ? 0xFFFFFF : th.textPrimary;
    brush_->SetColor(toD2D(icoCol));
    rt_->DrawRectangle(D2D1::RectF(546, 22, 566, 46), brush_, 1.8f);
    rt_->FillRectangle(D2D1::RectF(550, 22, 561, 30), brush_);
    rt_->DrawRectangle(D2D1::RectF(550, 35, 562, 46), brush_, 1.3f);
#endif

    // LOCK FX Button (580..612)
    bool fxLocked = controller_->getParamNormalized(kParamLockFx) >= 0.5;
    brush_->SetColor(toD2D(fxLocked ? th.accent : th.panelBg));
    rt_->FillRectangle(D2D1::RectF(580, 12, 612, 56), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(580, 12, 612, 56), brush_, 1.4f);
    drawText(L"FX\nLCK", 580, 12, 32, 44, fxLocked ? 0xFFFFFFu : th.textPrimary, 8.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    // Telemetry + Live BPM + Peak Bar (616..752)
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(616, 12, 752, 56), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(616, 12, 752, 56), brush_, 1.4f);

    int vox = controller_->liveVoices();
    double ramMb = static_cast<double>(controller_->liveRamBytes()) / (1024.0 * 1024.0);
    float cpu = controller_->liveCpuPct();
    double bpm = controller_->liveHostBpm();
    wchar_t line1[64], line2[64];
    swprintf(line1, 64, L"VOX:%d  RAM:%.1fM", vox, ramMb);
    swprintf(line2, 64, L"CPU:%.1f%% | %.0f BPM", cpu, bpm);
    drawText(line1, 621, 13, 128, 18, th.textPrimary, 8.6f, true);
    drawText(line2, 621, 31, 128, 18, vox > 0 ? th.accent : th.textMuted, 8.6f, true);

    float pk = std::clamp(controller_->liveOutLevel(), 0.0f, 1.0f);
    brush_->SetColor(toD2D(th.faderTrack));
    rt_->FillRectangle(D2D1::RectF(618, 51, 750, 54.5f), brush_);
    if (pk > 0.002f) {
        uint32_t pkCol = (pk > 0.94f) ? 0xFF3B30u : ((pk > 0.72f) ? th.accent : 0x28CD41u);
        brush_->SetColor(toD2D(pkCol));
        rt_->FillRectangle(D2D1::RectF(618, 51, 618 + 132.0f * pk, 54.5f), brush_);
    }

    // Panic (!) (756..788) & SET (792..828)
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(756, 12, 788, 56), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(756, 12, 788, 56), brush_, 1.4f);
    drawText(L"!", 756, 12, 32, 44, th.accent, 16.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    brush_->SetColor(toD2D(settingsOpen_ ? th.border : th.panelBg));
    rt_->FillRectangle(D2D1::RectF(792, 12, 828, 56), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(792, 12, 828, 56), brush_, 1.4f);
    drawText(L"SET", 792, 12, 36, 44, settingsOpen_ ? contrastText(th.border) : th.textPrimary, 10.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void WreckageWinView::drawTabs(const ThemePalette& th) {
#if WRECKAGE_CREATOR
    const wchar_t* tabNames[4] = { L"SOURCE", L"STAGE & MIX", L"PERFORM", L"MASTER FX" };
    for (int i = 0; i < 4; ++i) {
        float x = i * 210.0f;
        bool active = (i == activeTab_);
        brush_->SetColor(toD2D(active ? th.border : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(x, 68, x + 210, 106), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(x, 68, x + 210, 106), brush_, 1.5f);
        drawText(tabNames[i], x, 68, 210, 38, active ? contrastText(th.border) : th.textPrimary, 12.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
#else
    if (activeTab_ == 0) activeTab_ = 1;
    const wchar_t* tabNames[3] = { L"STAGE & MIX", L"PERFORM", L"MASTER FX" };
    for (int i = 0; i < 3; ++i) {
        float x = i * 280.0f;
        bool active = ((i + 1) == activeTab_);
        brush_->SetColor(toD2D(active ? th.border : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(x, 68, x + 280, 106), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(x, 68, x + 280, 106), brush_, 1.5f);
        drawText(tabNames[i], x, 68, 280, 38, active ? contrastText(th.border) : th.textPrimary, 12.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
#endif
}

void WreckageWinView::drawSourceTab(const ThemePalette& th) {
    // LEFT: PIANO KEY MAP (16..412, y:118..626)
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(16, 118, 412, 626), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(16, 118, 412, 626), brush_, 1.6f);

    drawText(L"PIANO KEY MAP (DRAG & DROP WAV)", 24, 124, 382, 22, th.textPrimary, 9.4f, true);

    const wchar_t* banks[3] = { L"BANK 1 (C3-B3)", L"BANK 2 (C4-B4)", L"BANK 3 (C5-B5)" };
    for (int b = 0; b < 3; ++b) {
        float bx = 26.0f + b * 126.0f;
        brush_->SetColor(toD2D(b == activeBank_ ? th.border : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(bx, 150, bx + 120, 176), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(bx, 150, bx + 120, 176), brush_, 1.2f);
        drawText(banks[b], bx, 150, 120, 26, b == activeBank_ ? contrastText(th.border) : th.textPrimary, 9.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    float pmX = 26.0f, pmY = 184.0f, pmW = 376.0f, pmH = 336.0f;
    float wKeyW = pmW / 7.0f;
    static const int kWhiteSemis[7] = { 0, 2, 4, 5, 7, 9, 11 };
    static const int kBlackSemis[5] = { 1, 3, 6, 8, 10 };
    static const int kBlackAfterWhiteIdx[5] = { 0, 1, 3, 4, 5 };

    for (int w = 0; w < 7; ++w) {
        int sIdx = activeBank_ * 12 + kWhiteSemis[w];
        const auto& sl = controller_->slotMirror(sIdx);
        bool sel = (sIdx == selectedSlot_);
        bool hasSamp = sl.hasAnySample();
        float kx = pmX + w * wKeyW;

        uint32_t fillCol = (hasSamp && sl.hasCustomColor) ? sl.keyColor : (sel ? 0xF3E6DCu : 0xFFFFFFu);
        brush_->SetColor(toD2D(fillCol));
        rt_->FillRectangle(D2D1::RectF(kx, pmY, kx + wKeyW, pmY + pmH), brush_);
        bool dropHov = (dropHoverSlot_ == sIdx);
        brush_->SetColor(toD2D(dropHov ? 0x28CD41u : (sel ? th.accent : 0x181C22u)));
        rt_->DrawRectangle(D2D1::RectF(kx, pmY, kx + wKeyW, pmY + pmH), brush_, (dropHov || sel) ? 2.8f : 1.2f);

        uint32_t txtCol = (hasSamp && sl.hasCustomColor) ? 0xFFFFFFu : 0x181C22u;
        std::wstring lbl = midiNoteName(sl.midiNote) + L"\n" + (hasSamp ? toWide(sl.name) : L"EMPTY");
        drawText(lbl.c_str(), kx + 2, pmY + pmH * 0.54f, wKeyW - 4, pmH * 0.34f, txtCol, 8.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

        if (sl.linkedSourceSlot >= 0 && sl.linkedSourceSlot < kTotalSlots) {
            std::wstring lkLbl = L"->" + midiNoteName(controller_->slotMirror(sl.linkedSourceSlot).midiNote);
            brush_->SetColor(toD2D(th.accent, 0.90f));
            rt_->FillRectangle(D2D1::RectF(kx + 4, pmY + pmH - 24, kx + wKeyW - 4, pmY + pmH - 8), brush_);
            drawText(lkLbl.c_str(), kx + 4, pmY + pmH - 24, wKeyW - 8, 16, 0xFFFFFFu, 7.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else if (hasSamp && sl.loopMode != LoopMode::Off) {
            brush_->SetColor(toD2D(0x181C22u, 0.80f));
            rt_->FillRectangle(D2D1::RectF(kx + 7, pmY + pmH - 24, kx + wKeyW - 7, pmY + pmH - 8), brush_);
            drawText(L"LOOP", kx + 7, pmY + pmH - 24, wKeyW - 14, 16, 0xFFFFFFu, 7.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else if (hasSamp && sl.chokeGroup > 0) {
            wchar_t chLbl[8]; swprintf(chLbl, 8, L"CH%d", sl.chokeGroup);
            brush_->SetColor(toD2D(th.border, 0.82f));
            rt_->FillRectangle(D2D1::RectF(kx + 10, pmY + pmH - 24, kx + wKeyW - 10, pmY + pmH - 8), brush_);
            drawText(chLbl, kx + 10, pmY + pmH - 24, wKeyW - 20, 16, 0xFFFFFFu, 7.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }

    float bKeyW = wKeyW * 0.64f;
    float bKeyH = pmH * 0.50f;
    for (int bk = 0; bk < 5; ++bk) {
        int sIdx = activeBank_ * 12 + kBlackSemis[bk];
        const auto& sl = controller_->slotMirror(sIdx);
        bool sel = (sIdx == selectedSlot_);
        bool hasSamp = sl.hasAnySample();
        float kx = pmX + (kBlackAfterWhiteIdx[bk] + 1) * wKeyW - bKeyW * 0.5f;

        uint32_t fillCol = (hasSamp && sl.hasCustomColor) ? sl.keyColor : 0x181C22u;
        brush_->SetColor(toD2D(fillCol));
        rt_->FillRectangle(D2D1::RectF(kx, pmY, kx + bKeyW, pmY + bKeyH), brush_);
        bool dropHov = (dropHoverSlot_ == sIdx);
        brush_->SetColor(toD2D(dropHov ? 0x28CD41u : (sel ? th.accent : 0x000000u)));
        rt_->DrawRectangle(D2D1::RectF(kx, pmY, kx + bKeyW, pmY + bKeyH), brush_, (dropHov || sel) ? 2.6f : 1.0f);
        if (sel) {
            brush_->SetColor(toD2D(th.accent));
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx + bKeyW * 0.5f, pmY + bKeyH - 10.0f), 4.5f, 4.5f), brush_);
        }
        std::wstring bLbl = midiNoteName(sl.midiNote) + (sl.linkedSourceSlot >= 0 ? (L"\n->" + midiNoteName(controller_->slotMirror(sl.linkedSourceSlot).midiNote)) : (hasSamp ? (L"\n" + toWide(sl.name)) : L""));
        drawText(bLbl.c_str(), kx + 1, pmY + 6.0f, bKeyW - 2, bKeyH - 18.0f, 0xFFFFFFu, 7.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Key Link Bar (y:528..558) - 0 MB Extra RAM Sample Sharing!
    {
        const auto& curSl = controller_->slotMirror(selectedSlot_);
        bool isSrc = (linkSourceSlot_ == selectedSlot_);
        std::wstring srcTxt = (linkSourceSlot_ >= 0)
            ? (L"SRC: " + midiNoteName(controller_->slotMirror(linkSourceSlot_).midiNote) + (isSrc ? L" (ACTIVE)" : L""))
            : (L"SET SRC (" + midiNoteName(curSl.midiNote) + L")");
        brush_->SetColor(toD2D(isSrc ? th.accent : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(26, 528, 210, 558), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(26, 528, 210, 558), brush_, 1.2f);
        drawText(srcTxt.c_str(), 26, 528, 184, 30, isSrc ? 0xFFFFFFu : th.textPrimary, 8.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

        bool isLinked = (curSl.linkedSourceSlot >= 0);
        bool canLink = (!isLinked && linkSourceSlot_ >= 0 && linkSourceSlot_ != selectedSlot_);
        std::wstring lnkTxt = isLinked
            ? (L"UNLINK (" + midiNoteName(controller_->slotMirror(curSl.linkedSourceSlot).midiNote) + L")")
            : (canLink ? (L"LINK -> " + midiNoteName(controller_->slotMirror(linkSourceSlot_).midiNote)) : L"LINK KEY");
        brush_->SetColor(toD2D(isLinked ? th.border : (canLink ? th.accent : th.headerBg)));
        rt_->FillRectangle(D2D1::RectF(218, 528, 402, 558), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(218, 528, 402, 558), brush_, 1.2f);
        drawText(lnkTxt.c_str(), 218, 528, 184, 30, (isLinked || canLink) ? 0xFFFFFFu : th.textMuted, 8.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    auto drawBottomBtn = [&](float x, float w, const wchar_t* label, bool primary) {
        brush_->SetColor(toD2D(primary ? th.accent : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(x, 568, x + w, 610), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(x, 568, x + w, 610), brush_, 1.2f);
        drawText(label, x, 568, w, 42, primary ? contrastText(th.accent) : th.textPrimary, 9.4f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    };
    drawBottomBtn(26,  90, L"+ LOAD WAV", true);
    drawBottomBtn(122, 90, L"SAVE AS",    false);
    drawBottomBtn(218, 90, L"CLEAR KEY",  false);
    drawBottomBtn(314, 88, L"RESET KIT",  false);

    // RIGHT: SINGLE-VELOCITY + 9 ROUND ROBIN + FULL-WIDTH WAVE EDITOR (372x266)
    auto& sl = controller_->slotMirror(selectedSlot_);
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(428, 118, 824, 626), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(428, 118, 824, 626), brush_, 1.6f);

    selectedVelLayer_ = 0;
    int nRRs = sl.rrCountInLayer(0);
    if (selectedRR_ >= nRRs) selectedRR_ = std::max(0, nRRs - 1);

    // Row 1 (y:124..146): Wide RR 1..9 + DEL
    drawText(L"RR:", 440, 124, 24, 22, th.textPrimary, 9.2f, true);
    for (int r = 0; r < kMaxRoundRobins; ++r) {
        float rx = 466.0f + r * 32.0f;
        bool exists = (r < nRRs);
        bool selR = (exists && r == selectedRR_);
        brush_->SetColor(toD2D(selR ? th.accent : (exists ? th.panelBg : th.headerBg)));
        rt_->FillRectangle(D2D1::RectF(rx, 124, rx + 29, 146), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(rx, 124, rx + 29, 146), brush_, 1.1f);
        std::wstring rLbl = std::to_wstring(r + 1);
        drawText(rLbl.c_str(), rx, 124, 29, 22, selR ? 0xFFFFFFu : (exists ? th.textPrimary : th.textMuted), 8.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // DEL Button (758..812)
    brush_->SetColor(toD2D(th.headerBg));
    rt_->FillRectangle(D2D1::RectF(758, 124, 812, 146), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(758, 124, 812, 146), brush_, 1.1f);
    drawText(L"DEL", 758, 124, 54, 22, nRRs > 0 ? th.accent : th.textMuted, 8.6f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    // Row 2: FULL-WIDTH WAVE EDITOR (x:440..812, w:372, y:152..418, h:266)
    float wx = 440.0f, wy = 152.0f, ww = 372.0f, wh = 266.0f;
    float waveAreaH = wh - 22.0f;
    brush_->SetColor(toD2D(th.bg));
    rt_->FillRectangle(D2D1::RectF(wx, wy, wx + ww, wy + wh), brush_);

    bool isNormed = false;
    if (nRRs > 0 && selectedRR_ < static_cast<int>(sl.velLayers[0].rrs.size())) {
        const auto& wi = sl.velLayers[0].rrs[static_cast<size_t>(selectedRR_)];
        isNormed = (std::fabs(wi.normGain - 1.0f) > 0.02f);
        float midY = wy + waveAreaH * 0.5f;
        brush_->SetColor(toD2D(th.textMuted, 0.30f));
        rt_->DrawLine(D2D1::Point2F(wx, midY), D2D1::Point2F(wx + ww, midY), brush_, 1.0f);

        float xStart = wx + wi.startNorm * ww;
        float xEnd   = wx + wi.endNorm * ww;
        float regW   = std::max(4.0f, xEnd - xStart);
        float xFadeIn  = xStart + wi.fadeInNorm * regW;
        float xFadeOut = xEnd - wi.fadeOutNorm * regW;

        if (sl.loopMode == LoopMode::BpmBeat || sl.loopMode == LoopMode::BpmPitch) {
            for (int beat = 0; beat < 4; ++beat) {
                float bxp = xStart + (beat / 4.0f) * regW;
                if (beat > 0) {
                    brush_->SetColor(toD2D(th.accent, 0.45f));
                    rt_->DrawLine(D2D1::Point2F(bxp, wy), D2D1::Point2F(bxp, wy + waveAreaH), brush_, 1.1f);
                }
                brush_->SetColor(toD2D(th.accent, 0.85f));
                rt_->FillRectangle(D2D1::RectF(bxp + 2, wy + 2, bxp + 16, wy + 16), brush_);
                std::wstring bt = std::to_wstring(beat + 1);
                drawText(bt.c_str(), bxp + 2, wy + 2, 14, 14, 0xFFFFFFu, 7.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        float barW = ww / static_cast<float>(kWavePeakBins);
        for (int b = 0; b < kWavePeakBins; ++b) {
            int srcBin = sl.reverse ? (kWavePeakBins - 1 - b) : b;
            float bxPos = wx + b * barW;
            float posN = static_cast<float>(b) / static_cast<float>(kWavePeakBins);
            bool inRegion = (posN >= wi.startNorm && posN <= wi.endNorm);

            float fadeGain = 1.0f;
            if (inRegion && sl.loopMode == LoopMode::Off) {
                if (bxPos < xFadeIn && (xFadeIn - xStart) > 1.0f)
                    fadeGain = std::clamp((bxPos - xStart) / (xFadeIn - xStart), 0.05f, 1.0f);
                else if (bxPos > xFadeOut && (xEnd - xFadeOut) > 1.0f)
                    fadeGain = std::clamp((xEnd - bxPos) / (xEnd - xFadeOut), 0.05f, 1.0f);
            }
            float pk = std::clamp(wi.peaks[static_cast<size_t>(srcBin)] * wi.normGain, 0.0f, 1.0f) * (inRegion ? fadeGain : 1.0f);
            float hHalf = std::max(1.0f, pk * (waveAreaH * 0.44f));
            brush_->SetColor(inRegion ? toD2D(th.textPrimary, 0.90f) : toD2D(th.textMuted, 0.25f));
            rt_->FillRectangle(D2D1::RectF(bxPos, midY - hHalf, bxPos + barW, midY + hHalf), brush_);
        }

        brush_->SetColor(toD2D(th.accent, 0.16f));
        if (xFadeIn > xStart + 2.0f) rt_->FillRectangle(D2D1::RectF(xStart, wy, xFadeIn, wy + waveAreaH), brush_);
        if (xEnd - xFadeOut > 2.0f)  rt_->FillRectangle(D2D1::RectF(xFadeOut, wy, xEnd, wy + waveAreaH), brush_);

        brush_->SetColor(toD2D(th.accent));
        rt_->DrawLine(D2D1::Point2F(xStart, wy), D2D1::Point2F(xStart, wy + waveAreaH), brush_, 2.2f);
        rt_->DrawLine(D2D1::Point2F(xEnd, wy),   D2D1::Point2F(xEnd, wy + waveAreaH),   brush_, 2.2f);
        rt_->DrawLine(D2D1::Point2F(xStart, wy + waveAreaH), D2D1::Point2F(xFadeIn, wy + 8.0f), brush_, 1.8f);
        rt_->DrawLine(D2D1::Point2F(xFadeOut, wy + 8.0f), D2D1::Point2F(xEnd, wy + waveAreaH), brush_, 1.8f);
        float fiBoxX = std::clamp(xFadeIn,  wx + 5.5f, wx + ww - 5.5f);
        float foBoxX = std::clamp(xFadeOut, wx + 5.5f, wx + ww - 5.5f);
        rt_->FillRectangle(D2D1::RectF(fiBoxX - 4.5f, wy + 4.0f, fiBoxX + 4.5f, wy + 13.0f), brush_);
        rt_->FillRectangle(D2D1::RectF(foBoxX - 4.5f, wy + 4.0f, foBoxX + 4.5f, wy + 13.0f), brush_);

        float ph = controller_->livePlayheadNorm();
        if (ph >= 0.0f && ph <= 1.0f) {
            float phX = wx + ph * ww;
            brush_->SetColor(toD2D(0x28CD41u));
            rt_->DrawLine(D2D1::Point2F(phX, wy), D2D1::Point2F(phX, wy + waveAreaH), brush_, 2.4f);
        }
    }

    // Wave Editor Info Footer + TRIM / NORM / RST buttons (y:396..418)
    brush_->SetColor(toD2D(th.headerBg));
    rt_->FillRectangle(D2D1::RectF(wx, wy + waveAreaH, wx + ww, wy + wh), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawLine(D2D1::Point2F(wx, wy + waveAreaH), D2D1::Point2F(wx + ww, wy + waveAreaH), brush_, 1.1f);
    wchar_t wInfo[96];
    swprintf(wInfo, 96, L"%s : %s  |  RR %d/%d", midiNoteName(sl.midiNote).c_str(), toWide(sl.name).c_str(),
             nRRs > 0 ? (selectedRR_ + 1) : 0, nRRs);
    drawText(wInfo, wx + 6, wy + waveAreaH, 224, 22, th.textPrimary, 7.8f, true);

    auto drawMiniWaveBtn = [&](float x, float w, const wchar_t* lbl, bool active) {
        brush_->SetColor(toD2D(active ? th.accent : th.panelBg));
        rt_->FillRectangle(D2D1::RectF(x, wy + waveAreaH + 3, x + w, wy + wh - 3), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(x, wy + waveAreaH + 3, x + w, wy + wh - 3), brush_, 1.0f);
        drawText(lbl, x, wy + waveAreaH + 3, w, 16, active ? 0xFFFFFFu : th.textPrimary, 7.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    };
    drawMiniWaveBtn(678, 40, L"TRIM", false);
    drawMiniWaveBtn(721, 40, L"NORM", isNormed);
    drawMiniWaveBtn(764, 44, L"RST",  false);

    brush_->SetColor(toD2D(dropHoverSlot_ >= 0 ? 0x28CD41u : th.border));
    rt_->DrawRectangle(D2D1::RectF(wx, wy, wx + ww, wy + wh), brush_, dropHoverSlot_ >= 0 ? 2.2f : 1.3f);

    // COLOR Row (y:427..445)
    drawText(L"COLOR:", 440, 427, 52, 18, th.textMuted, 8.8f, true);
    for (int c = 0; c < kNumKeyColors; ++c) {
        float sx = 496.0f + c * 26.0f;
        brush_->SetColor(toD2D(kStudioKeyColors[c]));
        rt_->FillRectangle(D2D1::RectF(sx, 427, sx + 21, 445), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(sx, 427, sx + 21, 445), brush_, (sl.hasCustomColor && sl.keyColor == kStudioKeyColors[c]) ? 2.4f : 1.0f);
    }

    // Toggles Row 1 (y:454..480)
    bool fMic = controller_->getParamNormalized(kParamGlobalFakeMic) >= 0.5;
    const wchar_t* gLabels[3] = {
        sl.fakeRR  ? L"SMART RR: ON"     : L"SMART RR: OFF",
        sl.fakeVel ? L"SMART VEL: ON"    : L"SMART VEL: OFF",
        fMic       ? L"GLOBAL MIC: ON"   : L"GLOBAL MIC: OFF"
    };
    bool gStates[3] = { sl.fakeRR, sl.fakeVel, fMic };
    for (int g = 0; g < 3; ++g) {
        float px = 440.0f + g * 126.0f;
        brush_->SetColor(toD2D(gStates[g] ? th.accent : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(px, 454, px + 118, 480), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(px, 454, px + 118, 480), brush_, 1.2f);
        drawText(gLabels[g], px, 454, 118, 26, gStates[g] ? 0xFFFFFFu : th.textPrimary, 8.6f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Toggles Row 2 (y:486..512): LOOP MODE (OFF / BPM:BEAT / BPM:PITCH / FREE) | SYNC BARS | REVERSE
    const wchar_t* loopTxt = L"LOOP: OFF";
    if (sl.loopMode == LoopMode::BpmBeat)       loopTxt = L"BPM: BEAT";
    else if (sl.loopMode == LoopMode::BpmPitch) loopTxt = L"BPM: PITCH";
    else if (sl.loopMode == LoopMode::Free)     loopTxt = L"LOOP: FREE";
    static const wchar_t* kBarLabels[5]  = { L"1/2 BAR", L"1 BAR", L"2 BARS", L"4 BARS", L"8 BARS" };
    static const wchar_t* kRateLabels[3] = { L"0.5x", L"1x", L"2x" };
    wchar_t syncTxt[40];
    swprintf(syncTxt, 40, L"%s (%s)", kBarLabels[std::clamp(sl.syncBarIdx, 0, 4)], kRateLabels[std::clamp(sl.syncRateIdx, 0, 2)]);
    const wchar_t* row2Txt[3] = { loopTxt, syncTxt, sl.reverse ? L"REVERSE: ON" : L"REVERSE: OFF" };
    bool loopOn = (sl.loopMode != LoopMode::Off);
    bool syncOn = (sl.loopMode == LoopMode::BpmBeat || sl.loopMode == LoopMode::BpmPitch);
    uint32_t row2Bg[3] = { loopOn ? th.accent : th.headerBg, syncOn ? th.border : th.headerBg, sl.reverse ? th.border : th.headerBg };
    uint32_t row2Fg[3] = { loopOn ? 0xFFFFFFu : th.textPrimary, syncOn ? contrastText(th.border) : th.textMuted, sl.reverse ? contrastText(th.border) : th.textPrimary };
    for (int d = 0; d < 3; ++d) {
        float dx = 440.0f + d * 126.0f;
        brush_->SetColor(toD2D(row2Bg[d]));
        rt_->FillRectangle(D2D1::RectF(dx, 486, dx + 118, 512), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(dx, 486, dx + 118, 512), brush_, 1.2f);
        drawText(row2Txt[d], dx, 486, 118, 26, row2Fg[d], 8.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // FADERS: Row 1 (GAIN | PITCH), Row 2 (ATTACK | DECAY | RELEASE)
    wchar_t vGain[32], vPitch[32], vAtt[32], vDec[32], vRel[32];
    formatDbLabel(vGain, 32, gainNormToDb(sl.gainNorm));
    formatSignedVal(vPitch, 32, (sl.pitch - 0.5f) * 48.0f, L"st");
    swprintf(vAtt, 32, L"%.0f ms", sl.attack * 200.0f);
    formatDecayLabel(vDec, 32, sl.decay);
    formatReleaseLabel(vRel, 32, sl.release);

    drawFader(440, 542, 178, 15, sl.gainNorm, L"GAIN",    vGain,  th);
    drawFader(634, 542, 178, 15, sl.pitch,    L"PITCH",   vPitch, th);
    drawFader(440, 592, 116, 15, sl.attack,   L"ATTACK",  vAtt,   th);
    drawFader(568, 592, 116, 15, sl.decay,    L"DECAY",   vDec,   th);
    drawFader(696, 592, 116, 15, sl.release,  L"RELEASE", vRel,   th, false);
}

void WreckageWinView::drawStageTab(const ThemePalette& th) {
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(16, 116, 824, 626), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(16, 116, 824, 626), brush_, 1.6f);

    const auto& selSl = controller_->slotMirror(selectedSlot_);
    std::wstring stageTitle = midiNoteName(selSl.midiNote) + L" : " + toWide(selSl.name);
    drawText(stageTitle.c_str(), 26, 122, 172, 26, th.textPrimary, 11.0f, true);

    // Per-Key M / S buttons (202..254)
    auto drawMini = [&](float x, float w, const wchar_t* txt, bool on, uint32_t onCol) {
        brush_->SetColor(toD2D(on ? onCol : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(x, 122, x + w, 148), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(x, 122, x + w, 148), brush_, 1.2f);
        drawText(txt, x, 122, w, 26, on ? 0xFFFFFFu : th.textPrimary, 8.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    };
    drawMini(202, 24, L"M", selSl.muted,  0xFF3B30u);
    drawMini(230, 24, L"S", selSl.soloed, 0xFFCC00u);

    // Banks B1 B2 B3 (262..386)
    const wchar_t* sBanks[3] = { L"B1", L"B2", L"B3" };
    for (int b = 0; b < 3; ++b) {
        float sbx = 262.0f + b * 42.0f;
        bool bAct = (b == activeBank_);
        brush_->SetColor(toD2D(bAct ? th.border : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(sbx, 122, sbx + 38, 148), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(sbx, 122, sbx + 38, 148), brush_, 1.2f);
        drawText(sBanks[b], sbx, 122, 38, 26, bAct ? contrastText(th.border) : th.textPrimary, 9.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // STAGE ON/OFF + GRID + FOLLOW + CENTER + MIX | DRUM sub-tab switcher
    bool stageOn = controller_->getParamNormalized(kParamStageOn) >= 0.5;
    drawMini(394, 90, stageOn ? L"STAGE: ON" : L"STAGE: OFF", stageOn, th.accent);
    drawMini(490, 68, stageGridSnap_ ? L"GRID: ON" : L"GRID", stageGridSnap_, th.accent);
    drawMini(564, 82, followMidi_ ? L"FOLLOW: ON" : L"FOLLOW", followMidi_, th.accent);
    drawMini(652, 72, L"CENTER", false, th.accent);

    // MIX | DRUM Sub-Tab Switcher (730..812)
    brush_->SetColor(toD2D(stageSubTab_ == 0 ? th.border : th.headerBg));
    rt_->FillRectangle(D2D1::RectF(730, 122, 770, 148), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(730, 122, 770, 148), brush_, 1.2f);
    drawText(L"MIX", 730, 122, 40, 26, stageSubTab_ == 0 ? contrastText(th.border) : th.textPrimary, 8.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    brush_->SetColor(toD2D(stageSubTab_ == 1 ? th.border : th.headerBg));
    rt_->FillRectangle(D2D1::RectF(772, 122, 812, 148), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(772, 122, 812, 148), brush_, 1.2f);
    drawText(L"DRUM", 772, 122, 40, 26, stageSubTab_ == 1 ? contrastText(th.border) : th.textPrimary, 8.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    // 3D Stage Box (32..808, y:156..358)
    brush_->SetColor(toD2D(th.bg));
    rt_->FillRectangle(D2D1::RectF(32, 156, 808, 358), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(32, 156, 808, 358), brush_, 1.4f);

    auto stageToScreen = [](float sx, float sy, float& outX, float& outY) {
        float ny = std::clamp(sy, 0.0f, 1.0f);
        float nx = std::clamp(sx, -1.0f, 1.0f);
        float halfW = 356.0f - ny * 124.0f;
        outX = 420.0f + nx * halfW;
        outY = 330.0f - ny * 150.0f;
    };

    float gridAlpha = stageOn ? 0.62f : 0.22f;
    brush_->SetColor(toD2D(th.textMuted, gridAlpha));
    for (int gy = 0; gy <= 4; ++gy) {
        float yNorm = gy / 4.0f;
        float xL, yL, xR, yR;
        stageToScreen(-1.0f, yNorm, xL, yL);
        stageToScreen( 1.0f, yNorm, xR, yR);
        rt_->DrawLine(D2D1::Point2F(xL, yL), D2D1::Point2F(xR, yR), brush_, 1.15f);
        for (int gx = -4; gx <= 4; ++gx) {
            float px, py;
            stageToScreen(gx / 4.0f, yNorm, px, py);
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), 2.5f, 2.5f), brush_);
        }
    }
    for (int gx = -4; gx <= 4; gx += 2) {
        float xF, yF, xB, yB;
        stageToScreen(gx / 4.0f, 0.0f, xF, yF);
        stageToScreen(gx / 4.0f, 1.0f, xB, yB);
        rt_->DrawLine(D2D1::Point2F(xF, yF), D2D1::Point2F(xB, yB), brush_, 1.15f);
    }

    drawText(L"BACK",  32, 158, 776, 15, th.textMuted, 8.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    drawText(L"FRONT", 32, 341, 776, 15, th.textMuted, 8.8f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    auto drawOneStageDot = [&](int sIdx, int displayNum, bool isSelected) {
        const auto& sl = controller_->slotMirror(sIdx);
        if (!sl.hasAnySample()) return;
        float nx, ny;
        stageToScreen(sl.stageX, sl.stageY, nx, ny);
        float rad = isSelected ? 15.0f : 11.0f;
        brush_->SetColor(toD2D(sl.hasCustomColor ? sl.keyColor : th.accent, stageOn ? 1.0f : 0.35f));
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nx, ny), rad, rad), brush_);
        brush_->SetColor(toD2D(th.border, stageOn ? 1.0f : 0.35f));
        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(nx, ny), rad, rad), brush_, isSelected ? 2.2f : 1.2f);
        if (isSelected && stageOn) {
            brush_->SetColor(toD2D(th.accent));
            rt_->DrawRectangle(D2D1::RectF(nx - 19, ny - 19, nx + 19, ny + 19), brush_, 1.8f);
        }
        std::wstring num = std::to_wstring(displayNum);
        drawText(num.c_str(), nx - 14, ny - 8, 28, 16, 0xFFFFFFu, 9.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    };
    for (int i = 0; i < 12; ++i) {
        int sIdx = activeBank_ * 12 + i;
        if (sIdx != selectedSlot_) drawOneStageDot(sIdx, i + 1, false);
    }
    if (selectedSlot_ >= activeBank_ * 12 && selectedSlot_ < (activeBank_ + 1) * 12) {
        drawOneStageDot(selectedSlot_, (selectedSlot_ % 12) + 1, true);
    }

    if (!stageOn) {
        brush_->SetColor(toD2D(th.panelBg, 0.72f));
        rt_->FillRectangle(D2D1::RectF(260, 236, 580, 276), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(260, 236, 580, 276), brush_, 1.4f);
        drawText(L"STAGE BYPASSED (RAW DRY MODE)", 260, 236, 320, 40, th.accent, 11.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Stage X / Y Faders (y:382)
    wchar_t vX[32], vY[32];
    formatSignedPct(vX, 32, static_cast<int>(std::round(selSl.stageX * 100.0f)));
    swprintf(vY, 32, L"%d%%", static_cast<int>(std::round(selSl.stageY * 100.0f)));
    drawFader(32,  382, 376, 13, (selSl.stageX + 1.0f) * 0.5f, L"STAGE X (PAN L/R)", vX, th, false, stageOn);
    drawFader(432, 382, 376, 13, selSl.stageY,                 L"STAGE Y (DEPTH)",   vY, th, false, stageOn);

    // Bottom Section (y:410..616): Switches between MIX (4 Mic Buses) and DRUM (Per-Drum Controls)
    if (stageSubTab_ == 0) {
        const wchar_t* micNames[4] = { L"CLOSE MIC", L"ROOM MIC", L"HALL MIC", L"SUB MIC" };
        for (int b = 0; b < 4; ++b) {
            float y = 434.0f + b * 44.0f;
            float val = static_cast<float>(controller_->getParamNormalized(kParamBusCloseGain + b));
            bool byp = controller_->getParamNormalized(kParamBusCloseBypass + b) >= 0.5;
            wchar_t vMic[32];
            formatDbLabel(vMic, 32, gainNormToDb(val));
            drawFader(32, y, 696, 14, val, micNames[b], vMic, th, false, !byp);

            brush_->SetColor(toD2D(byp ? th.headerBg : th.accent));
            rt_->FillRectangle(D2D1::RectF(738, y - 4, 808, y + 18), brush_);
            brush_->SetColor(toD2D(th.border));
            rt_->DrawRectangle(D2D1::RectF(738, y - 4, 808, y + 18), brush_, 1.2f);
            drawText(byp ? L"OFF" : L"ON", 738, y - 4, 70, 22, byp ? th.textMuted : 0xFFFFFFu, 9.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    } else {
        wchar_t vGain[32], vPitch[32], vAtt[32], vDec[32], vRel[32], vTL[32], vTH[32];
        formatDbLabel(vGain, 32, gainNormToDb(selSl.gainNorm));
        formatSignedVal(vPitch, 32, (selSl.pitch - 0.5f) * 48.0f, L"st");
        swprintf(vAtt, 32, L"%.0f ms", selSl.attack * 200.0f);
        formatDecayLabel(vDec, 32, selSl.decay);
        formatReleaseLabel(vRel, 32, selSl.release);
        formatSignedVal(vTL, 32, (selSl.toneLow - 0.5f) * 24.0f, L"dB");
        formatSignedVal(vTH, 32, (selSl.toneHigh - 0.5f) * 24.0f, L"dB");

        drawFader(32,  438, 376, 14, selSl.gainNorm, L"DRUM VOL / GAIN",   vGain,  th, false);
        drawFader(432, 438, 376, 14, selSl.pitch,    L"DRUM TUNE / PITCH", vPitch, th);
        drawFader(32,  488, 246, 14, selSl.attack,   L"DRUM ATTACK",       vAtt,   th);
        drawFader(297, 488, 246, 14, selSl.decay,    L"DRUM DECAY",        vDec,   th);
        drawFader(562, 488, 246, 14, selSl.release,  L"DRUM RELEASE",      vRel,   th, false);
        drawFader(32,  538, 376, 14, selSl.toneLow,  L"TONE LOW (110 Hz)",  vTL,    th);
        drawFader(432, 538, 376, 14, selSl.toneHigh, L"TONE HI (5.5 kHz)",  vTH,    th);

        auto drawDrumBtn = [&](float x, float w, const wchar_t* lbl, bool on, uint32_t col) {
            brush_->SetColor(toD2D(on ? col : th.headerBg));
            rt_->FillRectangle(D2D1::RectF(x, 578, x + w, 608), brush_);
            brush_->SetColor(toD2D(th.border));
            rt_->DrawRectangle(D2D1::RectF(x, 578, x + w, 608), brush_, 1.2f);
            drawText(lbl, x, 578, w, 30, on ? 0xFFFFFFu : th.textPrimary, 9.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        };
        drawDrumBtn(32,  248, selSl.reverse ? L"REVERSE: ON" : L"REVERSE: OFF", selSl.reverse, th.border);
        drawDrumBtn(296, 248, selSl.muted   ? L"MUTED"       : L"MUTE",         selSl.muted,   0xFF3B30u);
        drawDrumBtn(560, 248, selSl.soloed  ? L"SOLOED"      : L"SOLO",         selSl.soloed,  0xFFCC00u);
    }
}

void WreckageWinView::drawPerformTab(const ThemePalette& th) {
    const auto& sl = controller_->slotMirror(selectedSlot_);
    const auto& pf = sl.perf;

    // TOP PANEL: GLOBAL + VISUAL VELOCITY CURVE + CC# / MIDI VEL / VOICE CANCEL (y:116..290)
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(16, 116, 824, 290), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(16, 116, 824, 290), brush_, 1.6f);

    // Left: GLOBAL (28..196)
    drawText(L"GLOBAL", 28, 122, 168, 20, th.textMuted, 9.5f, true);
    bool gRR = controller_->getParamNormalized(kParamGlobalRR) >= 0.5;
    bool gVR = controller_->getParamNormalized(kParamGlobalVelRand) >= 0.5;
    auto drawToggle = [&](float x, float y, float w, float h, const wchar_t* txt, bool on, uint32_t onCol) {
        brush_->SetColor(toD2D(on ? onCol : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(x, y, x + w, y + h), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(x, y, x + w, y + h), brush_, 1.3f);
        drawText(txt, x, y, w, h, on ? 0xFFFFFFu : th.textPrimary, 9.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    };
    drawToggle(28, 150, 166, 48, gRR ? L"ROUND ROBIN\nON (4-PHASE)" : L"ROUND ROBIN\nOFF", gRR, th.accent);
    drawToggle(28, 208, 166, 48, gVR ? L"VEL RANDOM\nON" : L"VEL RANDOM\nOFF", gVR, th.accent);

    // Center: 3-Handle Visual VELOCITY CURVE (212..558)
    drawText(L"VELOCITY CURVE (DRAG MIN / MAX / BEND)", 212, 122, 346, 18, th.textPrimary, 9.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    float gx = 230.0f, gy = 144.0f, gw = 312.0f, gh = 112.0f;
    brush_->SetColor(toD2D(th.bg));
    rt_->FillRectangle(D2D1::RectF(gx, gy, gx + gw, gy + gh), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(gx, gy, gx + gw, gy + gh), brush_, 1.3f);

    float expPow = std::pow(2.5f, std::clamp(pf.velCurveBend, -1.0f, 1.0f));
    float lo = std::clamp(pf.velCurveMin, 0.0f, 0.90f);
    float hi = std::clamp(pf.velCurveMax, lo + 0.05f, 1.0f);

    float prevX = gx, prevY = gy + (1.0f - lo) * gh;
    for (int i = 1; i <= 48; ++i) {
        float u = i / 48.0f;
        float outV = lo + std::pow(u, expPow) * (hi - lo);
        float px = gx + u * gw;
        float py = gy + (1.0f - outV) * gh;
        brush_->SetColor(toD2D(th.accent, 0.22f));
        rt_->FillRectangle(D2D1::RectF(prevX, py, px, gy + gh), brush_);
        brush_->SetColor(toD2D(th.accent));
        rt_->DrawLine(D2D1::Point2F(prevX, prevY), D2D1::Point2F(px, py), brush_, 2.2f);
        prevX = px; prevY = py;
    }

    // Live MIDI Velocity green dot on curve
    float lvU = static_cast<float>(controller_->liveLastVel127()) / 127.0f;
    float lvOut = lo + std::pow(std::clamp(lvU, 0.01f, 1.0f), expPow) * (hi - lo);
    brush_->SetColor(toD2D(0x28CD41u));
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gx + lvU * gw, gy + (1.0f - lvOut) * gh), 4.5f, 4.5f), brush_);

    // Left MIN handle (214..226), Right MAX handle (546..558), Bottom BEND bar (230..542, y:262..276)
    float minY = gy + (1.0f - lo) * gh;
    float maxY = gy + (1.0f - hi) * gh;
    brush_->SetColor(toD2D(th.border));
    rt_->DrawLine(D2D1::Point2F(220, gy), D2D1::Point2F(220, gy + gh), brush_, 2.0f);
    rt_->DrawLine(D2D1::Point2F(552, gy), D2D1::Point2F(552, gy + gh), brush_, 2.0f);
    brush_->SetColor(toD2D(th.accent));
    rt_->FillRectangle(D2D1::RectF(214, minY - 4, 226, minY + 4), brush_);
    rt_->FillRectangle(D2D1::RectF(546, maxY - 4, 558, maxY + 4), brush_);

    float bendNorm = (pf.velCurveBend + 1.0f) * 0.5f;
    brush_->SetColor(toD2D(th.faderTrack));
    rt_->FillRectangle(D2D1::RectF(gx, 264, gx + gw, 276), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(gx, 264, gx + gw, 276), brush_, 1.2f);
    float bxPos = gx + bendNorm * (gw - 10.0f);
    brush_->SetColor(toD2D(th.accent));
    rt_->FillRectangle(D2D1::RectF(bxPos, 262, bxPos + 10.0f, 278), brush_);

    // Right: Clean VOICE CANCEL + RESET CURVE (576..810)
    drawToggle(576, 144, 234, 62, pf.voiceCancel ? L"VOICE CANCEL: ON\n(CLEAN CUT SAME KEY)" : L"VOICE CANCEL: OFF\n(POLYPHONIC OVERLAP)", pf.voiceCancel, th.accent);
    drawToggle(576, 216, 234, 40, L"RESET VELOCITY CURVE", false, th.border);

    // BOTTOM PANEL: PER-KEY PERFORMANCE + DYNAMIC MODE SUB-SETTINGS + RANDOM (y:298..626)
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(16, 298, 824, 626), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(16, 298, 824, 626), brush_, 1.6f);

    // Header Row (y:308..338)
    std::wstring keyBadge = midiNoteName(sl.midiNote) + L"  =  " + toWide(sl.name);
    brush_->SetColor(toD2D(th.headerBg));
    rt_->FillRectangle(D2D1::RectF(30, 308, 310, 338), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(30, 308, 310, 338), brush_, 1.2f);
    drawText(keyBadge.c_str(), 36, 308, 268, 30, th.textPrimary, 11.2f, true);

    drawToggle(326, 308, 196, 30, pf.perfOn ? L"PERFORMANCE : ON" : L"PERFORMANCE : OFF", pf.perfOn, th.accent);
    wchar_t chokeLbl[24];
    if (sl.chokeGroup > 0) swprintf(chokeLbl, 24, L"CHOKE: GRP %d", sl.chokeGroup);
    else swprintf(chokeLbl, 24, L"CHOKE: OFF");
    drawToggle(530, 308, 98, 30, chokeLbl, sl.chokeGroup > 0, th.accent);
    drawToggle(636, 308, 82, 30, L"COPY", false, th.border);
    drawToggle(726, 308, 82, 30, L"PASTE", false, th.border);

    // 5 Mode Buttons (y:352..392)
    const wchar_t* modeNames[5] = { L"CRESC", L"SWELL", L"FLAM", L"ROLL", L"REPEAT" };
    int curMode = static_cast<int>(pf.perfMode);
    for (int m = 0; m < 5; ++m) {
        float mx = 30.0f + m * 156.0f;
        bool act = (m == curMode);
        brush_->SetColor(toD2D(act ? (pf.perfOn ? th.accent : th.border) : th.headerBg));
        rt_->FillRectangle(D2D1::RectF(mx, 352, mx + 148, 392), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(mx, 352, mx + 148, 392), brush_, act ? 2.0f : 1.2f);
        drawText(modeNames[m], mx, 352, 148, 40, act ? 0xFFFFFFu : th.textPrimary, 11.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Left Dynamic Mode Sub-Panel (30..554, y:408..612)
    brush_->SetColor(toD2D(th.bg));
    rt_->FillRectangle(D2D1::RectF(30, 408, 554, 612), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(30, 408, 554, 612), brush_, 1.2f);

    wchar_t vA[32], vB[32];
    if (pf.perfMode == PerfMode::Cresc || pf.perfMode == PerfMode::Swell) {
        drawText(pf.perfMode == PerfMode::Cresc ? L"CRESCENDO LENGTH (TEMPO SYNC)" : L"SWELL LENGTH (TEMPO SYNC)",
                 44, 416, 496, 18, th.textMuted, 9.0f, true);
        const wchar_t* lenLbls[4] = { L"1/4 BAR", L"1/2 BAR", L"1/1 BAR", L"2/1 BARS" };
        for (int li = 0; li < 4; ++li) {
            float lx = 44.0f + li * 124.0f;
            bool act = (pf.perfLengthIdx == li);
            drawToggle(lx, 438, 116, 32, lenLbls[li], act, th.accent);
        }
        swprintf(vA, 32, L"%d%%", static_cast<int>(std::round(pf.perfRate * 100.0f)));
        swprintf(vB, 32, L"%d%%", static_cast<int>(std::round(pf.perfAmt * 100.0f)));
        drawFader(44, 512, 492, 15, pf.perfRate, L"RATE (DENSITY)", vA, th, false, pf.perfOn);
        drawFader(44, 572, 492, 15, pf.perfAmt,  L"AMT (DYNAMIC RANGE)", vB, th, false, pf.perfOn);
    } else if (pf.perfMode == PerfMode::Flam) {
        drawText(L"FLAM SETTINGS (LIVE DRUMMER GRACE HIT)", 44, 416, 496, 18, th.textMuted, 9.0f, true);
        double flamMs = 8.0 + (1.0 - pf.perfRate) * 47.0;
        swprintf(vA, 32, L"%d%%", static_cast<int>(std::round(pf.perfAmt * 100.0f)));
        swprintf(vB, 32, L"%.0f ms", flamMs);
        drawFader(44, 480, 492, 16, pf.perfAmt,  L"AMT (GRACE HIT LEVEL)", vA, th, false, pf.perfOn);
        drawFader(44, 554, 492, 16, pf.perfRate, L"RATE (FLAM TIGHTNESS)", vB, th, false, pf.perfOn);
    } else if (pf.perfMode == PerfMode::Roll) {
        drawText(L"ROLL SETTINGS (HOLD KEY FOR CONTINUOUS ROLL)", 44, 416, 496, 18, th.textMuted, 9.0f, true);
        bool rollSync = (pf.perfRollSource != 0);
        drawToggle(44, 456, 174, 48, rollSync ? L"TEMPO SYNC: ON\n(BPM LOCKED)" : L"TEMPO SYNC: OFF\n(FREE SPEED)", rollSync, th.accent);
        if (rollSync) {
            static const wchar_t* kRollRates[6] = { L"1/4", L"1/8", L"1/8T", L"1/16", L"1/16T", L"1/32" };
            int rIdx = std::clamp(static_cast<int>(std::round(pf.perfRate * 5.0f)), 0, 5);
            swprintf(vA, 32, L"%s", kRollRates[rIdx]);
        } else {
            double rollMs = 35.0 + (1.0 - pf.perfRate) * 165.0;
            swprintf(vA, 32, L"%.0f ms", rollMs);
        }
        drawFader(238, 474, 298, 16, pf.perfRate, L"ROLL RATE (SPEED)", vA, th, false, pf.perfOn);
    } else {
        // REPEAT Mode
        static const wchar_t* kRepRates[6] = { L"1/4", L"1/8", L"1/8T", L"1/16", L"1/16T", L"1/32" };
        static const wchar_t* kRepLens[6]  = { L"2 HITS", L"3 HITS", L"4 HITS", L"6 HITS", L"8 HITS", L"16 HITS" };
        static const wchar_t* kRepAcc[5]   = { L"ACCENT: OFF", L"ACCENT: UP", L"ACCENT: DOWN", L"ACCENT: FIRST", L"ACCENT: LAST" };
        int rIdx = std::clamp(static_cast<int>(std::round(pf.perfRate * 5.0f)), 0, 5);
        int lIdx = std::clamp(pf.perfLengthIdx, 0, 5);
        int aIdx = std::clamp(pf.perfRepeatAccent, 0, 4);

        wchar_t rBtn[32], lBtn[32];
        swprintf(rBtn, 32, L"RATE: %s", kRepRates[rIdx]);
        swprintf(lBtn, 32, L"LENGTH: %s", kRepLens[lIdx]);
        drawToggle(44, 430, 164, 42, rBtn, true, th.border);
        drawToggle(44, 484, 164, 42, lBtn, true, th.border);
        drawToggle(44, 538, 164, 42, pf.perfRepeatLoop ? L"LOOP: ON (HOLD)" : L"LOOP: OFF", pf.perfRepeatLoop, th.accent);

        drawToggle(224, 430, 312, 42, kRepAcc[aIdx], aIdx > 0, th.accent);
        swprintf(vA, 32, L"%d%%", static_cast<int>(std::round(pf.perfAmt * 100.0f)));
        drawFader(224, 510, 312, 15, pf.perfAmt, L"ACCENT AMT", vA, th, false, pf.perfOn);
        drawToggle(224, 548, 312, 34, pf.perfRepeatRamp ? L"CURVE INVERT / RAMP: ON" : L"CURVE INVERT / RAMP: OFF", pf.perfRepeatRamp, th.border);
    }

    // Right Column: RANDOM (Humanize TIME & VEL) (570..808, y:408..612)
    brush_->SetColor(toD2D(th.bg));
    rt_->FillRectangle(D2D1::RectF(570, 408, 808, 612), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(570, 408, 808, 612), brush_, 1.2f);
    drawText(L"RANDOM (HUMANIZE)", 584, 418, 210, 20, th.textPrimary, 9.6f, true);

    wchar_t vRt[32], vRv[32];
    swprintf(vRt, 32, L"%.0f ms", pf.randTime * 25.0f);
    swprintf(vRv, 32, L"+/- %d%%", static_cast<int>(std::round(pf.randVel * 25.0f)));
    drawFader(584, 486, 210, 15, pf.randTime, L"TIME", vRt, th, false);
    drawFader(584, 560, 210, 15, pf.randVel,  L"VEL",  vRv, th, false);
}

void WreckageWinView::drawMasterFxTab(const ThemePalette& th) {
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(16, 116, 824, 626), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(16, 116, 824, 626), brush_, 1.6f);

    static const wchar_t* modNames[6] = { L"FILTER", L"EQ", L"COMP", L"SAT", L"DELAY", L"REVERB" };
    static const ParamID modOnIds[6] = { kParamFilterOn, kParamEqOn, kParamCompOn, kParamSatOn, kParamDelayOn, kParamRevOn };

    for (int m = 0; m < 6; ++m) {
        float bx = 28.0f + m * 131.0f;
        float by = 128.0f;
        float bw = 123.0f, bh = 74.0f;
        bool selected = (m == activeFxModule_);
        bool isOn = controller_->getParamNormalized(modOnIds[m]) >= 0.5;

        brush_->SetColor(toD2D(selected ? th.border : th.bg));
        rt_->FillRectangle(D2D1::RectF(bx, by, bx + bw, by + bh), brush_);
        brush_->SetColor(toD2D(selected ? th.accent : th.border));
        rt_->DrawRectangle(D2D1::RectF(bx, by, bx + bw, by + bh), brush_, selected ? 2.2f : 1.3f);

        float ledX = bx + bw - 16.0f, ledY = by + 14.0f;
        if (isOn) {
            brush_->SetColor(toD2D(th.accent));
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ledX, ledY), 7.5f, 7.5f), brush_);
        }
        brush_->SetColor(toD2D(isOn ? (selected ? th.panelBg : th.border) : th.textMuted));
        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ledX, ledY), 7.5f, 7.5f), brush_, 1.6f);

        uint32_t fg = selected ? contrastText(th.border) : th.textPrimary;
        brush_->SetColor(toD2D(fg));
        float cx = bx + 42.0f, cy = by + 28.0f;
        if (m == 0) {
            rt_->DrawLine(D2D1::Point2F(cx - 18, cy - 6), D2D1::Point2F(cx + 2, cy - 6), brush_, 2.0f);
            rt_->DrawLine(D2D1::Point2F(cx + 2, cy - 6), D2D1::Point2F(cx + 18, cy + 10), brush_, 2.0f);
        } else if (m == 1) {
            rt_->DrawLine(D2D1::Point2F(cx - 20, cy + 4), D2D1::Point2F(cx - 6, cy - 8), brush_, 2.0f);
            rt_->DrawLine(D2D1::Point2F(cx - 6, cy - 8), D2D1::Point2F(cx + 6, cy + 6), brush_, 2.0f);
            rt_->DrawLine(D2D1::Point2F(cx + 6, cy + 6), D2D1::Point2F(cx + 20, cy - 2), brush_, 2.0f);
        } else if (m == 2) {
            rt_->DrawLine(D2D1::Point2F(cx - 16, cy + 10), D2D1::Point2F(cx, cy - 2), brush_, 2.0f);
            rt_->DrawLine(D2D1::Point2F(cx, cy - 2), D2D1::Point2F(cx + 18, cy - 6), brush_, 2.0f);
        } else if (m == 3) {
            rt_->DrawLine(D2D1::Point2F(cx - 16, cy + 8), D2D1::Point2F(cx - 4, cy + 6), brush_, 2.0f);
            rt_->DrawLine(D2D1::Point2F(cx - 4, cy + 6), D2D1::Point2F(cx + 4, cy - 6), brush_, 2.0f);
            rt_->DrawLine(D2D1::Point2F(cx + 4, cy - 6), D2D1::Point2F(cx + 16, cy - 8), brush_, 2.0f);
        } else if (m == 4) {
            rt_->DrawLine(D2D1::Point2F(cx - 12, cy - 8), D2D1::Point2F(cx - 12, cy + 8), brush_, 2.2f);
            rt_->DrawLine(D2D1::Point2F(cx, cy - 4), D2D1::Point2F(cx, cy + 8), brush_, 2.0f);
            rt_->DrawLine(D2D1::Point2F(cx + 12, cy), D2D1::Point2F(cx + 12, cy + 8), brush_, 1.8f);
        } else {
            rt_->DrawRectangle(D2D1::RectF(cx - 14, cy - 6, cx + 6, cy + 10), brush_, 1.6f);
            rt_->DrawRectangle(D2D1::RectF(cx - 6, cy - 11, cx + 14, cy + 5), brush_, 1.6f);
        }

        drawText(modNames[m], bx, by + 44, bw, 24, fg, 11.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    brush_->SetColor(toD2D(th.bg));
    rt_->FillRectangle(D2D1::RectF(28, 214, 812, 612), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(28, 214, 812, 612), brush_, 1.4f);

    bool modEnabled = controller_->getParamNormalized(modOnIds[activeFxModule_]) >= 0.5;
    float outLvl = controller_->liveOutLevel();
    wchar_t v1[32], v2[32], v3[32], v4[32], v5[32], v6[32];

    if (activeFxModule_ == 0) {
        drawText(L"FILTER", 44, 220, 320, 20, th.textPrimary, 11.5f, true);
        static const wchar_t* fTypes[8] = { L"LP 24dB", L"LP 12dB", L"HP 24dB", L"HP 12dB", L"BP 12dB", L"BP 24dB", L"PEAK", L"NOTCH" };
        int ft = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamFilterType) * 7.0)), 0, 7);
        for (int t = 0; t < 8; ++t) {
            float tx = 44.0f + t * 94.0f;
            brush_->SetColor(toD2D(t == ft ? th.accent : th.headerBg));
            rt_->FillRectangle(D2D1::RectF(tx, 244, tx + 88, 272), brush_);
            brush_->SetColor(toD2D(th.border));
            rt_->DrawRectangle(D2D1::RectF(tx, 244, tx + 88, 272), brush_, 1.2f);
            drawText(fTypes[t], tx, 244, 88, 28, t == ft ? 0xFFFFFF : th.textPrimary, 9.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        float cNorm = static_cast<float>(controller_->getParamNormalized(kParamFilterCutoff));
        float rNorm = static_cast<float>(controller_->getParamNormalized(kParamFilterRes));

        float cx = 44.0f, cy = 280.0f, cw = 748.0f, ch = 98.0f;
        brush_->SetColor(toD2D(th.panelBg));
        rt_->FillRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_, 1.2f);

        float midY = cy + ch * 0.45f;
        brush_->SetColor(toD2D(th.textMuted, 0.35f));
        rt_->DrawLine(D2D1::Point2F(cx, midY), D2D1::Point2F(cx + cw, midY), brush_, 1.0f);

        float cutX = cx + cNorm * cw;
        float resBump = rNorm * (ch * 0.34f);
        brush_->SetColor(toD2D(modEnabled ? th.accent : th.textMuted));
        float px0 = cx, py0 = midY;
        for (int s = 1; s <= 72; ++s) {
            float u = s / 72.0f;
            float px = cx + u * cw;
            float diff = u - cNorm;
            float resTerm = resBump * std::exp(-(diff * diff) / 0.0025f);
            float py = midY;
            if (ft == 0 || ft == 1) {
                float slope = (ft == 0) ? 18.0f : 10.0f;
                float drop = (diff > 0.0f) ? std::min(ch * 0.48f, diff * slope * ch * 0.14f) : 0.0f;
                py = midY - resTerm + drop;
            } else if (ft == 2 || ft == 3) {
                float slope = (ft == 2) ? 18.0f : 10.0f;
                float drop = (diff < 0.0f) ? std::min(ch * 0.48f, (-diff) * slope * ch * 0.14f) : 0.0f;
                py = midY - resTerm + drop;
            } else if (ft == 4 || ft == 5) {
                float dist = std::fabs(diff);
                py = (cy + ch - 10.0f) - (ch * 0.50f + resTerm * 0.6f) * std::exp(-(dist * dist) / 0.015f);
            } else if (ft == 6) {
                py = midY - (ch * 0.25f + resTerm) * std::exp(-(diff * diff) / 0.006f);
            } else {
                py = midY + (ch * 0.38f) * std::exp(-(diff * diff) / (0.003f + (1.0f - rNorm) * 0.01f));
            }
            py = std::clamp(py, cy + 6.0f, cy + ch - 6.0f);
            if (s > 1) rt_->DrawLine(D2D1::Point2F(px0, py0), D2D1::Point2F(px, py), brush_, 2.2f);
            px0 = px; py0 = py;
        }
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cutX, std::clamp(midY - resBump, cy + 8.0f, cy + ch - 8.0f)), 5.5f, 5.5f), brush_);

        float hz = 20.0f * std::pow(1000.0f, cNorm);
        if (hz >= 1000.0f) swprintf(v1, 32, L"%.2f kHz", hz / 1000.0f);
        else swprintf(v1, 32, L"%.0f Hz", hz);
        swprintf(v2, 32, L"%d%%", static_cast<int>(std::round(rNorm * 100.0f)));

        drawFader(44, 412, 748, 16, cNorm, L"CUTOFF FREQUENCY", v1, th, false, modEnabled);
        drawFader(44, 468, 748, 16, rNorm, L"RESONANCE",        v2, th, false, modEnabled);
    }
    else if (activeFxModule_ == 1) {
        drawText(L"3-BAND EQ", 44, 220, 320, 20, th.textPrimary, 11.5f, true);
        float cx = 44.0f, cy = 244.0f, cw = 748.0f, ch = 122.0f;
        brush_->SetColor(toD2D(th.panelBg));
        rt_->FillRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_, 1.2f);

        float lf = static_cast<float>(controller_->getParamNormalized(kParamEqLowFreq));
        float lg = static_cast<float>(controller_->getParamNormalized(kParamEqLowGain));
        float mf = static_cast<float>(controller_->getParamNormalized(kParamEqMidFreq));
        float mg = static_cast<float>(controller_->getParamNormalized(kParamEqMidGain));
        float hf = static_cast<float>(controller_->getParamNormalized(kParamEqHighFreq));
        float hg = static_cast<float>(controller_->getParamNormalized(kParamEqHighGain));

        float nx[3] = { cx + (0.06f + lf * 0.24f) * cw, cx + (0.34f + mf * 0.32f) * cw, cx + (0.70f + hf * 0.24f) * cw };
        float ny[3] = { cy + (1.0f - lg) * ch, cy + (1.0f - mg) * ch, cy + (1.0f - hg) * ch };
        float midY = cy + ch * 0.5f;

        if (outLvl > 0.002f) {
            brush_->SetColor(toD2D(th.accent, 0.22f));
            int nBars = 48;
            float bw = cw / static_cast<float>(nBars);
            for (int sb = 0; sb < nBars; ++sb) {
                float u = (sb + 0.5f) / static_cast<float>(nBars);
                float px = cx + u * cw;
                float eqBoost = 1.0f;
                for (int b = 0; b < 3; ++b) {
                    float d = (px - nx[b]) / 68.0f;
                    eqBoost += ((midY - ny[b]) / (ch * 0.5f)) * 0.65f * std::exp(-d * d);
                }
                float specShape = (1.0f - u * 0.65f) * (0.65f + 0.35f * std::sin(u * 23.0f + outLvl * 12.0f));
                float barH = std::clamp(outLvl * specShape * std::max(0.2f, eqBoost) * ch * 1.15f, 2.0f, ch - 6.0f);
                rt_->FillRectangle(D2D1::RectF(cx + sb * bw + 1.0f, cy + ch - barH, cx + (sb + 1) * bw - 1.0f, cy + ch), brush_);
            }
        }

        brush_->SetColor(toD2D(th.textMuted, 0.4f));
        rt_->DrawLine(D2D1::Point2F(cx, midY), D2D1::Point2F(cx + cw, midY), brush_, 1.0f);

        brush_->SetColor(toD2D(modEnabled ? th.accent : th.textMuted));
        float prevX = cx, prevY = midY;
        for (int s = 1; s <= 64; ++s) {
            float px = cx + (s / 64.0f) * cw;
            float dy = 0.0f;
            for (int b = 0; b < 3; ++b) {
                float d = (px - nx[b]) / 68.0f;
                dy += (ny[b] - midY) * std::exp(-d * d);
            }
            float py = std::clamp(midY + dy, cy + 4.0f, cy + ch - 4.0f);
            rt_->DrawLine(D2D1::Point2F(prevX, prevY), D2D1::Point2F(px, py), brush_, 2.2f);
            prevX = px; prevY = py;
        }
        for (int b = 0; b < 3; ++b) {
            brush_->SetColor(toD2D(modEnabled ? th.accent : th.textMuted));
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nx[b], ny[b]), 7.5f, 7.5f), brush_);
            brush_->SetColor(toD2D(th.border));
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(nx[b], ny[b]), 7.5f, 7.5f), brush_, 1.5f);
        }

        swprintf(v1, 32, L"%.0f Hz", 30.0f + lf * 270.0f);
        formatSignedVal(v2, 32, (lg - 0.5f) * 24.0f, L"dB");
        swprintf(v3, 32, L"%.0f Hz", 250.0f + mf * 3750.0f);
        formatSignedVal(v4, 32, (mg - 0.5f) * 24.0f, L"dB");
        swprintf(v5, 32, L"%.1f kHz", (2500.0f + hf * 13500.0f) / 1000.0f);
        formatSignedVal(v6, 32, (hg - 0.5f) * 24.0f, L"dB");

        drawFader(44,  404, 236, 12, lf, L"LOW FREQ",          v1, th, false, modEnabled);
        drawFader(300, 404, 236, 12, mf, L"MID FREQ",          v3, th, false, modEnabled);
        drawFader(556, 404, 236, 12, hf, L"HIGH FREQ",         v5, th, false, modEnabled);

        drawFader(44,  462, 236, 12, lg, L"LOW GAIN",  v2, th, false,  modEnabled);
        drawFader(300, 462, 236, 12, mg, L"MID GAIN",  v4, th, false,  modEnabled);
        drawFader(556, 462, 236, 12, hg, L"HIGH GAIN", v6, th, false,  modEnabled);
    }
    else if (activeFxModule_ == 2) {
        float cTh = static_cast<float>(controller_->getParamNormalized(kParamCompThresh));
        float cRt = static_cast<float>(controller_->getParamNormalized(kParamCompRatio));
        float cAt = static_cast<float>(controller_->getParamNormalized(kParamCompAttack));
        float cRl = static_cast<float>(controller_->getParamNormalized(kParamCompRelease));
        float cKn = static_cast<float>(controller_->getParamNormalized(kParamCompKnee));
        float cMk = static_cast<float>(controller_->getParamNormalized(kParamCompMakeup));

        float gr = controller_->liveGrDb();
        wchar_t hdrGr[80];
        swprintf(hdrGr, 80, L"COMPRESSOR    GR: -%.1f dB", gr);
        drawText(hdrGr, 44, 220, 748, 20, th.textPrimary, 11.0f, true);

        float cx = 44.0f, cy = 242.0f, cw = 748.0f, ch = 84.0f;
        brush_->SetColor(toD2D(th.panelBg));
        rt_->FillRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_, 1.2f);

        float ratio = 1.0f + cRt * 11.0f;
        float threshX = cx + cTh * cw;
        brush_->SetColor(toD2D(th.textMuted, 0.35f));
        rt_->DrawLine(D2D1::Point2F(threshX, cy), D2D1::Point2F(threshX, cy + ch), brush_, 1.0f);

        brush_->SetColor(toD2D(modEnabled ? th.accent : th.textMuted));
        float p0x = cx, p0y = cy + ch - 8.0f;
        float p1x = threshX, p1y = p0y - cTh * (ch - 16.0f);
        float remW = std::max(10.0f, (cx + cw) - p1x);
        float p2y = std::max(cy + 8.0f, p1y - (remW / ratio));
        rt_->DrawLine(D2D1::Point2F(p0x, p0y), D2D1::Point2F(p1x, p1y), brush_, 2.0f);
        rt_->DrawLine(D2D1::Point2F(p1x, p1y), D2D1::Point2F(cx + cw, p2y), brush_, 2.2f);

        float grNorm = std::clamp(gr / 18.0f, 0.0f, 1.0f);
        float outNorm = std::clamp(outLvl, 0.0f, 1.0f);
        brush_->SetColor(toD2D(th.faderTrack));
        rt_->FillRectangle(D2D1::RectF(cx + cw - 200.0f, cy + 12.0f, cx + cw - 16.0f, cy + 26.0f), brush_);
        rt_->FillRectangle(D2D1::RectF(cx + cw - 200.0f, cy + 44.0f, cx + cw - 16.0f, cy + 58.0f), brush_);
        brush_->SetColor(toD2D(th.accent));
        rt_->FillRectangle(D2D1::RectF(cx + cw - 200.0f, cy + 12.0f, cx + cw - 200.0f + 184.0f * grNorm, cy + 26.0f), brush_);
        brush_->SetColor(toD2D(0x28CD41));
        rt_->FillRectangle(D2D1::RectF(cx + cw - 200.0f, cy + 44.0f, cx + cw - 200.0f + 184.0f * outNorm, cy + 58.0f), brush_);
        drawText(L"GAIN REDUCTION", cx + cw - 200.0f, cy + 27.0f, 184.0f, 14.0f, th.textMuted, 8.0f, true);
        drawText(L"OUTPUT LEVEL",   cx + cw - 200.0f, cy + 59.0f, 184.0f, 14.0f, th.textMuted, 8.0f, true);

        swprintf(v1, 32, L"%.1f dB", -36.0f + cTh * 36.0f);
        swprintf(v2, 32, L"%.1f : 1", ratio);
        swprintf(v3, 32, L"%.1f ms", 0.5f + cAt * 79.5f);
        swprintf(v4, 32, L"%.0f ms", 15.0f + cRl * 385.0f);
        swprintf(v5, 32, L"%.1f dB", cKn * 12.0f);
        formatSignedVal(v6, 32, (cMk - 0.5f) * 24.0f, L"dB");

        drawFader(44,  362, 356, 13, cTh, L"THRESHOLD",       v1, th, false,  modEnabled);
        drawFader(436, 362, 356, 13, cRt, L"RATIO",           v2, th, false, modEnabled);
        drawFader(44,  416, 356, 13, cAt, L"ATTACK",          v3, th, false, modEnabled);
        drawFader(436, 416, 356, 13, cRl, L"RELEASE",         v4, th, false, modEnabled);
        drawFader(44,  470, 356, 13, cKn, L"KNEE / SHOULDER", v5, th, false, modEnabled);
        drawFader(436, 470, 356, 13, cMk, L"MAKEUP",  v6, th, false,  modEnabled);
    }
    else if (activeFxModule_ == 3) {
        int sMode = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamSatMode) * 3.0)), 0, 3);
        float sDr = static_cast<float>(controller_->getParamNormalized(kParamSatDrive));
        float sWm = static_cast<float>(controller_->getParamNormalized(kParamSatWarmth));
        float sMx = static_cast<float>(controller_->getParamNormalized(kParamSatMix));

        drawText(L"SATURATOR", 44, 220, 240, 24, th.textPrimary, 11.5f, true);
        const wchar_t* sModes[4] = { L"TAPE", L"TUBE", L"CRUSH", L"CLIP" };
        for (int sm = 0; sm < 4; ++sm) {
            float sx = 456.0f + sm * 85.0f;
            brush_->SetColor(toD2D(sm == sMode ? th.accent : th.headerBg));
            rt_->FillRectangle(D2D1::RectF(sx, 220, sx + 79, 244), brush_);
            brush_->SetColor(toD2D(th.border));
            rt_->DrawRectangle(D2D1::RectF(sx, 220, sx + 79, 244), brush_, 1.2f);
            drawText(sModes[sm], sx, 220, 79, 24, sm == sMode ? 0xFFFFFF : th.textPrimary, 9.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        float cx = 44.0f, cy = 248.0f, cw = 748.0f, ch = 74.0f;
        brush_->SetColor(toD2D(th.panelBg));
        rt_->FillRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_, 1.2f);

        float midY = cy + ch * 0.5f;
        brush_->SetColor(toD2D(th.textMuted, 0.45f));
        float dx0 = cx + 16.0f, dy0 = midY;
        for (int i = 1; i <= 80; ++i) {
            float t = i / 80.0f;
            float px = cx + 16.0f + t * (cw - 32.0f);
            float py = midY - std::sin(t * 6.0f * kPi) * (ch * 0.34f);
            rt_->DrawLine(D2D1::Point2F(dx0, dy0), D2D1::Point2F(px, py), brush_, 1.2f);
            dx0 = px; dy0 = py;
        }

        brush_->SetColor(toD2D(modEnabled ? th.accent : th.textMuted));
        float px0 = cx + 16.0f, py0 = midY;
        for (int i = 1; i <= 80; ++i) {
            float t = i / 80.0f;
            float px = cx + 16.0f + t * (cw - 32.0f);
            float baseW = std::sin(t * 6.0f * kPi);
            float satW = baseW;
            if (sMode == 0) { // TAPE
                float drv = 1.0f + sDr * 4.0f;
                satW = std::tanh(baseW * drv);
            } else if (sMode == 1) { // TUBE (asymmetric triode)
                float drv = 1.0f + sDr * 5.5f;
                float bias = 0.25f + sDr * 0.35f;
                satW = std::tanh(baseW * drv + bias) - std::tanh(bias) * 0.5f;
            } else if (sMode == 2) { // CRUSH (hard transistor)
                float drv = 1.0f + sDr * 10.0f;
                float a = baseW * drv;
                satW = (a / (1.0f + std::fabs(a) * 0.65f)) * 1.15f;
            } else { // CLIP (flat-top drum clipper)
                float drv = 1.0f + sDr * 4.5f;
                float a = std::clamp(baseW * drv, -1.25f, 1.25f);
                satW = a - (a * a * a) / 6.75f;
            }
            float blended = baseW * (1.0f - sMx) + satW * sMx;
            float py = midY - std::clamp(blended, -1.08f, 1.08f) * (ch * 0.34f);
            rt_->DrawLine(D2D1::Point2F(px0, py0), D2D1::Point2F(px, py), brush_, 2.2f);
            px0 = px; py0 = py;
        }

        swprintf(v1, 32, L"%d%%", static_cast<int>(std::round(sDr * 100.0f)));
        formatSignedPct(v2, 32, static_cast<int>(std::round((sWm - 0.5f) * 200.0f)));
        swprintf(v3, 32, L"%d%%", static_cast<int>(std::round(sMx * 100.0f)));

        drawFader(44, 356, 748, 16, sDr, L"DRIVE",       v1, th, false,  modEnabled);
        drawFader(44, 412, 748, 16, sWm, L"TONE (TILT)", v2, th, false, modEnabled);
        drawFader(44, 468, 748, 16, sMx, L"MIX",         v3, th, false,  modEnabled);
    }
    else if (activeFxModule_ == 4) {
        int dMode = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamDelayMode) * 2.0)), 0, 2);
        float dTm = static_cast<float>(controller_->getParamNormalized(kParamDelayTime));
        float dFb = static_cast<float>(controller_->getParamNormalized(kParamDelayFeedback));
        float dTn = static_cast<float>(controller_->getParamNormalized(kParamDelayTone));
        float dWd = static_cast<float>(controller_->getParamNormalized(kParamDelayWidth));
        float dMx = static_cast<float>(controller_->getParamNormalized(kParamDelayMix));

        float timeMs = 20.0f + dTm * 780.0f;
        int fbPct = static_cast<int>(std::round(dFb * 88.0f));
        int wdPct = static_cast<int>(std::round(dWd * 100.0f));
        drawText(L"DELAY", 44, 220, 220, 24, th.textPrimary, 11.5f, true);

        const wchar_t* dModes[3] = { L"STEREO", L"PING-PONG", L"TAPE" };
        for (int dm = 0; dm < 3; ++dm) {
            float dx = 496.0f + dm * 100.0f;
            brush_->SetColor(toD2D(dm == dMode ? th.accent : th.headerBg));
            rt_->FillRectangle(D2D1::RectF(dx, 220, dx + 94, 244), brush_);
            brush_->SetColor(toD2D(th.border));
            rt_->DrawRectangle(D2D1::RectF(dx, 220, dx + 94, 244), brush_, 1.2f);
            drawText(dModes[dm], dx, 220, 94, 24, dm == dMode ? 0xFFFFFF : th.textPrimary, 9.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        float cx = 44.0f, cy = 248.0f, cw = 748.0f, ch = 76.0f;
        brush_->SetColor(toD2D(th.panelBg));
        rt_->FillRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_, 1.2f);

        float tapSpacing = 28.0f + dTm * 92.0f;
        float amp = 1.0f;
        if (dMode == 1) { // PING-PONG: Alternating L (up) / R (down) taps from center line
            float midY = cy + ch * 0.5f;
            brush_->SetColor(toD2D(th.textMuted, 0.40f));
            rt_->DrawLine(D2D1::Point2F(cx + 8.0f, midY), D2D1::Point2F(cx + cw - 8.0f, midY), brush_, 1.0f);
            drawText(L"L", cx + 6, cy + 4, 16, 16, th.textMuted, 8.5f, true);
            drawText(L"R", cx + 6, cy + ch - 20, 16, 16, th.textMuted, 8.5f, true);
            for (int tap = 0; tap < 10; ++tap) {
                float tx = cx + 28.0f + tap * tapSpacing;
                if (tx > cx + cw - 14.0f) break;
                float thgt = std::max(4.0f, amp * (ch * 0.42f));
                brush_->SetColor(toD2D(modEnabled ? (tap == 0 ? th.textPrimary : th.accent) : th.textMuted));
                if ((tap & 1) == 0) rt_->FillRectangle(D2D1::RectF(tx - 4.5f, midY - thgt, tx + 4.5f, midY), brush_);
                else rt_->FillRectangle(D2D1::RectF(tx - 4.5f, midY, tx + 4.5f, midY + thgt), brush_);
                amp *= std::clamp(dFb + 0.14f, 0.05f, 0.92f);
            }
        } else {
            float baseY = cy + ch - 8.0f;
            for (int tap = 0; tap < 10; ++tap) {
                float tx = cx + 26.0f + tap * tapSpacing;
                if (tx > cx + cw - 14.0f) break;
                float thgt = std::max(4.0f, amp * (ch - 18.0f));
                if (dMode == 2 && tap > 0) { // TAPE warm glow
                    brush_->SetColor(toD2D(modEnabled ? th.accent : th.textMuted, 0.25f));
                    rt_->FillRectangle(D2D1::RectF(tx - 8.0f, baseY - thgt, tx + 8.0f, baseY), brush_);
                }
                brush_->SetColor(toD2D(modEnabled ? (tap == 0 ? th.textPrimary : th.accent) : th.textMuted));
                rt_->FillRectangle(D2D1::RectF(tx - 4.0f, baseY - thgt, tx + 4.0f, baseY), brush_);
                amp *= std::clamp(dFb + 0.14f, 0.05f, 0.92f);
            }
        }

        swprintf(v1, 32, L"%.0f ms", timeMs);
        swprintf(v2, 32, L"%d%%", fbPct);
        swprintf(v3, 32, L"%d%%", static_cast<int>(std::round(dTn * 100.0f)));
        swprintf(v4, 32, L"%d%%", wdPct);
        swprintf(v5, 32, L"%d%%", static_cast<int>(std::round(dMx * 100.0f)));

        drawFader(44,  358, 356, 13, dTm, L"DELAY TIME", v1, th, false,  modEnabled);
        drawFader(436, 358, 356, 13, dFb, L"FEEDBACK",   v2, th, false, modEnabled);
        drawFader(44,  412, 356, 13, dTn, L"TONE",       v3, th, false, modEnabled);
        drawFader(436, 412, 356, 13, dWd, L"WIDTH",      v4, th, false, modEnabled);
        drawFader(44,  468, 748, 13, dMx, L"DELAY MIX",  v5, th, false,  modEnabled);
    }
    else {
        int rMode = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamRevMode) * 2.0)), 0, 2);
        float rPd = static_cast<float>(controller_->getParamNormalized(kParamRevPreDelay));
        float rDc = static_cast<float>(controller_->getParamNormalized(kParamRevDecay));
        float rSz = static_cast<float>(controller_->getParamNormalized(kParamRevSize));
        float rLc = static_cast<float>(controller_->getParamNormalized(kParamRevLowCut));
        float rHc = static_cast<float>(controller_->getParamNormalized(kParamRevHighCut));
        float rMx = static_cast<float>(controller_->getParamNormalized(kParamRevMix));

        float pdMs = rPd * 120.0f;
        float decSec = 0.2f + rDc * 5.8f;
        drawText(L"REVERB", 44, 220, 220, 24, th.textPrimary, 11.5f, true);

        const wchar_t* rModes[3] = { L"ROOM", L"PLATE", L"HALL" };
        for (int rm = 0; rm < 3; ++rm) {
            float rx = 520.0f + rm * 90.0f;
            brush_->SetColor(toD2D(rm == rMode ? th.accent : th.headerBg));
            rt_->FillRectangle(D2D1::RectF(rx, 220, rx + 84, 244), brush_);
            brush_->SetColor(toD2D(th.border));
            rt_->DrawRectangle(D2D1::RectF(rx, 220, rx + 84, 244), brush_, 1.2f);
            drawText(rModes[rm], rx, 220, 84, 24, rm == rMode ? 0xFFFFFF : th.textPrimary, 9.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        float cx = 44.0f, cy = 248.0f, cw = 748.0f, ch = 76.0f;
        brush_->SetColor(toD2D(th.panelBg));
        rt_->FillRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(cx, cy, cx + cw, cy + ch), brush_, 1.2f);

        float boxW = 24.0f + rSz * 52.0f;
        float boxH = 22.0f + rSz * 38.0f;
        brush_->SetColor(toD2D(modEnabled ? th.accent : th.textMuted, 0.25f));
        rt_->FillRectangle(D2D1::RectF(cx + 14.0f, cy + (ch - boxH) * 0.5f, cx + 14.0f + boxW, cy + (ch + boxH) * 0.5f), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(cx + 14.0f, cy + (ch - boxH) * 0.5f, cx + 14.0f + boxW, cy + (ch + boxH) * 0.5f), brush_, 1.4f);

        float waveStartX = cx + 104.0f;
        float midY = cy + ch * 0.5f;
        float prePx = waveStartX + rPd * 110.0f;
        float tailSpan = std::max(80.0f, (0.25f + rDc * 0.75f) * (cw - (prePx - cx) - 24.0f));
        brush_->SetColor(toD2D(modEnabled ? th.accent : th.textMuted));
        rt_->DrawLine(D2D1::Point2F(waveStartX, midY), D2D1::Point2F(prePx, midY), brush_, 1.5f);

        float prevX = prePx, prevTop = midY - (ch * 0.38f * rMx + 4.0f), prevBot = midY + (ch * 0.38f * rMx + 4.0f);
        for (int s = 1; s <= 48; ++s) {
            float t = s / 48.0f;
            float px = prePx + t * tailSpan;
            float env = std::exp(-t * (2.2f + (1.0f - rDc) * 3.5f)) * (0.35f + 0.65f * rMx);
            float hHalf = env * (ch * 0.42f);
            float topY = midY - hHalf, botY = midY + hHalf;
            rt_->DrawLine(D2D1::Point2F(prevX, prevTop), D2D1::Point2F(px, topY), brush_, 2.0f);
            rt_->DrawLine(D2D1::Point2F(prevX, prevBot), D2D1::Point2F(px, botY), brush_, 2.0f);
            prevX = px; prevTop = topY; prevBot = botY;
        }

        swprintf(v1, 32, L"%.0f ms", pdMs);
        swprintf(v2, 32, L"%.2f s",  decSec);
        swprintf(v3, 32, L"%d%%",    static_cast<int>(std::round(rSz * 100.0f)));
        swprintf(v4, 32, L"%.0f Hz", 20.0f + rLc * 480.0f);
        swprintf(v5, 32, L"%.1f kHz",(1500.0f + rHc * 16500.0f) / 1000.0f);
        swprintf(v6, 32, L"%d%%",    static_cast<int>(std::round(rMx * 100.0f)));

        drawFader(44,  354, 356, 12, rPd, L"PRE-DELAY",  v1, th, false, modEnabled);
        drawFader(436, 354, 356, 12, rDc, L"DECAY TIME", v2, th, false,  modEnabled);
        drawFader(44,  408, 356, 12, rSz, L"SIZE",       v3, th, false, modEnabled);
        drawFader(436, 408, 356, 12, rLc, L"LOW CUT",    v4, th, false, modEnabled);
        drawFader(44,  462, 356, 12, rHc, L"HIGH CUT",   v5, th, false, modEnabled);
        drawFader(436, 462, 356, 12, rMx, L"REVERB MIX", v6, th, false,  modEnabled);
    }

    bool mb  = controller_->getParamNormalized(kParamMonoBass) >= 0.5;
    bool lim = controller_->getParamNormalized(kParamLimiterOn) >= 0.5;
    brush_->SetColor(toD2D(mb ? th.border : th.headerBg));
    rt_->FillRectangle(D2D1::RectF(44, 548, 400, 594), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(44, 548, 400, 594), brush_, 1.3f);
    drawText(mb ? L"MONO SUB BASS (<120 Hz): ON" : L"MONO SUB BASS (<120 Hz): OFF", 44, 548, 356, 46, mb ? contrastText(th.border) : th.textPrimary, 10.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    brush_->SetColor(toD2D(lim ? th.border : th.headerBg));
    rt_->FillRectangle(D2D1::RectF(436, 548, 792, 594), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(436, 548, 792, 594), brush_, 1.3f);
    drawText(lim ? L"MASTER SAFETY LIMITER: ON" : L"MASTER SAFETY LIMITER: OFF", 436, 548, 356, 46, lim ? contrastText(th.border) : th.textPrimary, 10.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
}


void WreckageWinView::drawPunishAndKeyboard(const ThemePalette& th) {
    brush_->SetColor(toD2D(th.punishBg));
    rt_->FillRectangle(D2D1::RectF(0, 636, 840, 724), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawLine(D2D1::Point2F(0, 636), D2D1::Point2F(840, 636), brush_, 1.8f);

    bool punOn = controller_->getParamNormalized(kParamPunishOn) >= 0.5;
    brush_->SetColor(toD2D(punOn ? th.accent : 0x363D47));
    rt_->FillRectangle(D2D1::RectF(18, 656, 126, 704), brush_);
    brush_->SetColor(toD2D(0xFFFFFF));
    rt_->DrawRectangle(D2D1::RectF(18, 656, 126, 704), brush_, 1.2f);
    drawText(punOn ? L"PUNISH" : L"PUNISH OFF", 18, 656, 108, 48, 0xFFFFFF, punOn ? 18.0f : 12.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    float punVal = static_cast<float>(controller_->getParamNormalized(kParamPunishAmount));
    brush_->SetColor(toD2D(0x363D47));
    rt_->FillRectangle(D2D1::RectF(138, 668, 488, 692), brush_);
    brush_->SetColor(toD2D(punOn ? th.accent : 0x7A818A));
    rt_->FillRectangle(D2D1::RectF(138, 668, 138 + 350 * punVal, 692), brush_);
    brush_->SetColor(toD2D(0xFFFFFF));
    rt_->DrawRectangle(D2D1::RectF(138, 668, 488, 692), brush_, 1.2f);

    int pm = static_cast<int>(std::round(controller_->getParamNormalized(kParamPunishMode) * 2.0));
    const wchar_t* pModes[3] = { L"GENTLY NOW", L"HURT ME PLENTY", L"NIGHTMARE" };
    for (int i = 0; i < 3; ++i) {
        float bx = 506.0f + i * 108.0f;
        brush_->SetColor(toD2D((i == pm && punOn) ? th.accent : 0x2E353F));
        rt_->FillRectangle(D2D1::RectF(bx, 654, bx + 102, 706), brush_);
        brush_->SetColor(toD2D(i == pm ? 0xFFFFFF : 0x7A818A));
        rt_->DrawRectangle(D2D1::RectF(bx, 654, bx + 102, 706), brush_, 1.3f);
        drawText(pModes[i], bx, 654, 102, 52, 0xFFFFFF, 10.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Bottom 3-Octave Keyboard (C3 - B5): Single unified pressed check (Mouse + MIDI) with clear press shift & highlight
    brush_->SetColor(toD2D(th.headerBg));
    rt_->FillRectangle(D2D1::RectF(0, 724, 840, 840), brush_);

    static const int kWhiteOffsets[7] = { 0, 2, 4, 5, 7, 9, 11 };
    static const bool kHasBlackAfter[7] = { true, true, false, true, true, true, false };
    float kbX = 42.0f, whiteW = 36.0f, kbY = 732.0f, kbH = 98.0f;

    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(8, kbY, 36, kbY + kbH), brush_);
    rt_->FillRectangle(D2D1::RectF(804, kbY, 832, kbY + kbH), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(8, kbY, 36, kbY + kbH), brush_, 1.2f);
    rt_->DrawRectangle(D2D1::RectF(804, kbY, 832, kbY + kbH), brush_, 1.2f);
    drawText(L"<", 8, kbY, 28, kbH, th.textPrimary, 14.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    drawText(L">", 804, kbY, 28, kbH, th.textPrimary, 14.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    auto getNoteColor = [&](int note, uint32_t& outCol) -> bool {
        for (int i = 0; i < kTotalSlots; ++i) {
            const auto& sl = controller_->slotMirror(i);
            if (sl.midiNote == note && sl.hasAnySample() && sl.hasCustomColor && !sl.muted) {
                outCol = sl.keyColor;
                return true;
            }
        }
        return false;
    };

    for (int oct = 0; oct < 3; ++oct) {
        for (int k = 0; k < 7; ++k) {
            int note = kBaseMidiNote + (oct + keyboardOctaveOffset_) * 12 + kWhiteOffsets[k];
            bool pressed = isNotePhysicallyDown(note);
            float kx = kbX + (oct * 7 + k) * whiteW;
            float pressShift = pressed ? 4.0f : 0.0f;

            uint32_t keyCol = 0;
            bool hasCol = getNoteColor(note, keyCol);

            uint32_t fillRgb = 0xFFFFFF;
            if (pressed) fillRgb = hasCol ? 0xFFFFFF : 0xFFE2CF;
            else if (hasCol) fillRgb = keyCol;

            brush_->SetColor(toD2D(fillRgb));
            rt_->FillRectangle(D2D1::RectF(kx, kbY + pressShift, kx + whiteW, kbY + kbH), brush_);
            if (pressed) {
                brush_->SetColor(toD2D(th.accent, 0.35f));
                rt_->FillRectangle(D2D1::RectF(kx + 1, kbY + pressShift, kx + whiteW - 1, kbY + kbH - 1), brush_);
            }
            brush_->SetColor(toD2D(pressed ? th.accent : 0x181C22));
            rt_->DrawRectangle(D2D1::RectF(kx, kbY + pressShift, kx + whiteW, kbY + kbH), brush_, pressed ? 2.4f : 1.1f);

            if (k == 0) {
                std::wstring cLbl = L"C" + std::to_wstring((note / 12) - 1);
                uint32_t lblCol = (!pressed && hasCol) ? 0xFFFFFF : 0x222222;
                drawText(cLbl.c_str(), kx, kbY + kbH - 22, whiteW, 16, lblCol, 8.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
    }

    for (int oct = 0; oct < 3; ++oct) {
        for (int k = 0; k < 7; ++k) {
            if (!kHasBlackAfter[k]) continue;
            int note = kBaseMidiNote + (oct + keyboardOctaveOffset_) * 12 + kWhiteOffsets[k] + 1;
            bool pressed = isNotePhysicallyDown(note);
            float kx = kbX + (oct * 7 + k + 1) * whiteW - 11.0f;
            float pressShift = pressed ? 4.0f : 0.0f;

            uint32_t keyCol = 0;
            bool hasCol = getNoteColor(note, keyCol);
            uint32_t fillRgb = 0x181C22;
            if (pressed) fillRgb = 0xFFFFFF;
            else if (hasCol) fillRgb = keyCol;

            brush_->SetColor(toD2D(fillRgb));
            rt_->FillRectangle(D2D1::RectF(kx, kbY + pressShift, kx + 22.0f, kbY + 58.0f), brush_);
            brush_->SetColor(toD2D(pressed ? th.accent : 0x000000));
            rt_->DrawRectangle(D2D1::RectF(kx, kbY + pressShift, kx + 22.0f, kbY + 58.0f), brush_, pressed ? 2.2f : 1.0f);
        }
    }
}


void WreckageWinView::drawSettingsOverlay(const ThemePalette& th) {
    brush_->SetColor(toD2D(0x000000, 0.45f));
    rt_->FillRectangle(D2D1::RectF(0, 68, 840, 840), brush_);
    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(140, 120, 700, 610), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(140, 120, 700, 610), brush_, 2.0f);

    drawText(L"WRECKAGE SETTINGS", 160, 130, 480, 28, th.textPrimary, 12.5f, true);
    drawText(L"[ X ]", 644, 130, 44, 28, th.accent, 13.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    drawText(L"1. UI THEME", 160, 168, 400, 20, th.textMuted, 10.0f, true);
    int curTh = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamThemeIndex) * 9.0)), 0, 9);
    int defTh = controller_->defaultThemeIndex();
    brush_->SetColor(toD2D(curTh == defTh ? th.headerBg : th.accent));
    rt_->FillRectangle(D2D1::RectF(564, 166, 680, 188), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(564, 166, 680, 188), brush_, 1.1f);
    drawText(curTh == defTh ? L"DEFAULT SAVED" : L"SET DEFAULT", 564, 166, 116, 22, curTh == defTh ? th.textMuted : 0xFFFFFFu, 8.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    for (int t = 0; t < kNumThemes; ++t) {
        int col = t % 2, row = t / 2;
        float bx = 160.0f + col * 264.0f;
        float by = 194.0f + row * 38.0f;
        bool active = (t == curTh);
        brush_->SetColor(toD2D(active ? th.border : th.bg));
        rt_->FillRectangle(D2D1::RectF(bx, by, bx + 252, by + 32), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(bx, by, bx + 252, by + 32), brush_, 1.2f);
        std::wstring tLbl = toWide(kThemes[t].name) + (t == defTh ? L"  [DEF]" : L"");
        drawText(tLbl.c_str(), bx + 10, by, 232, 32, active ? contrastText(th.border) : th.textPrimary, 10.2f, true);
    }

    drawText(L"2. WINDOW ZOOM", 160, 396, 400, 20, th.textMuted, 10.0f, true);
    int zIdx = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamUiZoom) * 2.0)), 0, 2);
    int defZ = controller_->defaultZoomIndex();
    brush_->SetColor(toD2D(zIdx == defZ ? th.headerBg : th.accent));
    rt_->FillRectangle(D2D1::RectF(564, 394, 680, 416), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(564, 394, 680, 416), brush_, 1.1f);
    drawText(zIdx == defZ ? L"DEFAULT SAVED" : L"SET DEFAULT", 564, 394, 116, 22, zIdx == defZ ? th.textMuted : 0xFFFFFFu, 8.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);

    const wchar_t* zLabels[3] = { L"75%", L"100%", L"125%" };
    for (int z = 0; z < 3; ++z) {
        float bx = 160.0f + z * 176.0f;
        brush_->SetColor(toD2D(z == zIdx ? th.border : th.bg));
        rt_->FillRectangle(D2D1::RectF(bx, 422, bx + 168, 456), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(bx, 422, bx + 168, 456), brush_, 1.2f);
        std::wstring zLbl = std::wstring(zLabels[z]) + (z == defZ ? L"  [DEF]" : L"");
        drawText(zLbl.c_str(), bx, 422, 168, 34, z == zIdx ? contrastText(th.border) : th.textPrimary, 10.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    drawText(L"3. VELOCITY CURVE & LIBRARY", 160, 474, 520, 20, th.textMuted, 10.0f, true);
    int vc = static_cast<int>(std::round(controller_->getParamNormalized(kParamVelCurve) * 2.0));
    const wchar_t* vcLabels[3] = { L"SOFT CURVE", L"LINEAR CURVE", L"HARD CURVE" };
    for (int v = 0; v < 3; ++v) {
        float bx = 160.0f + v * 176.0f;
        brush_->SetColor(toD2D(v == vc ? th.accent : th.bg));
        rt_->FillRectangle(D2D1::RectF(bx, 500, bx + 168, 534), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(bx, 500, bx + 168, 534), brush_, 1.2f);
        drawText(vcLabels[v], bx, 500, 168, 34, v == vc ? 0xFFFFFF : th.textPrimary, 10.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    brush_->SetColor(toD2D(th.border));
    rt_->FillRectangle(D2D1::RectF(160, 550, 680, 590), brush_);
    std::wstring rootBtn = controller_->rootLibraryDir().empty()
        ? L"SET ROOT SAMPLE LIBRARY FOLDER..."
        : (L"ROOT FOLDER: " + controller_->rootLibraryDir());
    drawText(rootBtn.c_str(), 168, 550, 504, 40, contrastText(th.border), 10.5f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
}


LRESULT CALLBACK WreckageWinView::editSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WreckageWinView* self = reinterpret_cast<WreckageWinView*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);
    WNDPROC orig = self->origEditProc_;
    if (msg == WM_GETDLGCODE) return DLGC_WANTALLKEYS;
    if (msg == WM_KEYDOWN) {
        if (wParam == VK_RETURN) { self->commitInlineRename(); return 0; }
        if (wParam == VK_ESCAPE) { self->cancelInlineRename(); return 0; }
    }
    if (msg == WM_CHAR && (wParam == L'\r' || wParam == 27)) return 0;
    return orig ? CallWindowProcW(orig, hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

void WreckageWinView::startInlineRename() {
    if (!hwnd_ || renameEdit_) return;
    renamingSlot_ = selectedSlot_;
    int px = static_cast<int>(std::round(36.0f * uiScale_));
    int py = static_cast<int>(std::round(440.0f * uiScale_));
    int pw = static_cast<int>(std::round(356.0f * uiScale_));
    int ph = static_cast<int>(std::round(30.0f * uiScale_));

    std::wstring cur = toWide(controller_->slotMirror(renamingSlot_).name);
    renameEdit_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", cur.c_str(),
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_CENTER,
        px, py, pw, ph, hwnd_, reinterpret_cast<HMENU>(9001), getPluginModuleHandle(), nullptr);
    if (renameEdit_) {
        SetWindowLongPtrW(renameEdit_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        origEditProc_ = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(renameEdit_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WreckageWinView::editSubclassProc)));
        SendMessageW(renameEdit_, EM_SETLIMITTEXT, 20, 0);
        SendMessageW(renameEdit_, EM_SETSEL, 0, -1);
        SetFocus(renameEdit_);
    }
}

void WreckageWinView::commitInlineRename() {
    if (!renameEdit_) return;
    HWND ed = renameEdit_;
    renameEdit_ = nullptr;
    WNDPROC orig = origEditProc_;
    origEditProc_ = nullptr;
    if (orig) SetWindowLongPtrW(ed, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
    SetWindowLongPtrW(ed, GWLP_USERDATA, 0);

    wchar_t buf[64] = {0};
    GetWindowTextW(ed, buf, 64);
    std::string u8 = toUtf8(buf);
    int sl = renamingSlot_;
    renamingSlot_ = -1;
    if (!u8.empty() && sl >= 0) controller_->uiRenameSlot(sl, u8);
    DestroyWindow(ed);
    if (hwnd_) SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void WreckageWinView::cancelInlineRename() {
    if (!renameEdit_) return;
    HWND ed = renameEdit_;
    renameEdit_ = nullptr;
    WNDPROC orig = origEditProc_;
    origEditProc_ = nullptr;
    if (orig) SetWindowLongPtrW(ed, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
    SetWindowLongPtrW(ed, GWLP_USERDATA, 0);
    renamingSlot_ = -1;
    DestroyWindow(ed);
    if (hwnd_) SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}


void WreckageWinView::applyZoomIndex(int idx) {
    idx = std::clamp(idx, 0, 2);
    controller_->uiSetParam(kParamUiZoom, idx * 0.5);
    int px = zoomIndexToPixels(idx);
    uiScale_ = static_cast<float>(px) / static_cast<float>(kBaseUiSize);
    ViewRect newRect(0, 0, px, px);
    if (plugFrame) plugFrame->resizeView(this, &newRect);
    else onSize(&newRect);
}

void WreckageWinView::openRootFolderDialog() {
    ComApartmentGuard guard;
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg)))) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        if (SUCCEEDED(dlg->Show(hwnd_))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR psz = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz))) {
                    controller_->rootLibraryDir() = psz;
                    controller_->saveGlobalConfig();
                    browserCurrentDir_.clear();
                    selectedCategory_ = 0;
                    browserCatScroll_ = 0;
                    browserItemScroll_ = 0;
                    CoTaskMemFree(psz);
                    rescanRootDirectory();
                }
                item->Release();
            }
        }
        dlg->Release();
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void WreckageWinView::openLoadWavDialog() {
    ComApartmentGuard guard;
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg)))) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM);
        COMDLG_FILTERSPEC spec[] = { { L"WAV Audio", L"*.wav" }, { L"All Files", L"*.*" } };
        dlg->SetFileTypes(2, spec);
        if (SUCCEEDED(dlg->Show(hwnd_))) {
            IShellItemArray* arr = nullptr;
            if (SUCCEEDED(dlg->GetResults(&arr))) {
                DWORD count = 0;
                arr->GetCount(&count);
                int prevRRCount = controller_->slotMirror(selectedSlot_).rrCountInLayer(selectedVelLayer_);
                for (DWORD i = 0; i < count; ++i) {
                    IShellItem* item = nullptr;
                    if (SUCCEEDED(arr->GetItemAt(i, &item))) {
                        PWSTR psz = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz))) {
                            controller_->uiLoadWavFile(selectedSlot_, psz, selectedVelLayer_);
                            CoTaskMemFree(psz);
                        }
                        item->Release();
                    }
                }
                if (count > 0) {
                    selectedRR_ = std::clamp(prevRRCount, 0, kMaxRoundRobins - 1);
                    controller_->uiSelectSlot(selectedSlot_, selectedVelLayer_);
                }
                arr->Release();
            }
        }
        dlg->Release();
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void WreckageWinView::openExportNm6Dialog(bool forceSaveAs) {
    if (!forceSaveAs && !controller_->lastSavedNm6Path().empty()) {
        controller_->uiExportNm6File(controller_->lastSavedNm6Path());
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    ComApartmentGuard guard;
    IFileSaveDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg)))) {
        COMDLG_FILTERSPEC spec[] = { { L"WRECKAGE Pack", L"*.rkg" } };
        dlg->SetFileTypes(1, spec);
        dlg->SetDefaultExtension(L"rkg");
        if (SUCCEEDED(dlg->Show(hwnd_))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR psz = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz))) {
                    controller_->uiExportNm6File(psz);
                    controller_->activePresetName() = toUtf8(std::filesystem::path(psz).stem().wstring());
                    CoTaskMemFree(psz);
                }
                item->Release();
            }
        }
        dlg->Release();
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}



void WreckageWinView::drawPresetDropdown(const ThemePalette& th) {
    // Cascading Real-Name Folder-to-Preset Dropdown directly below Header Preset Box (x:272..502)
    int numCats = static_cast<int>(browserCategories_.size());
    int visibleCats = std::min(12, std::max(1, numCats));
    float menuX = 272.0f, menuY = 58.0f, menuW = 230.0f;
    float rowH = 26.0f;
    float menuH = visibleCats * rowH + (WRECKAGE_CREATOR ? 64.0f : 38.0f);

    brush_->SetColor(toD2D(th.panelBg));
    rt_->FillRectangle(D2D1::RectF(menuX, menuY, menuX + menuW, menuY + menuH), brush_);
    brush_->SetColor(toD2D(th.border));
    rt_->DrawRectangle(D2D1::RectF(menuX, menuY, menuX + menuW, menuY + menuH), brush_, 1.8f);

    if (numCats == 0) {
        drawText(L"(No Root Folder Set)", menuX + 8, menuY + 2, menuW - 16, rowH, th.textMuted, 9.5f, false);
    } else {
        int maxOff = std::max(0, numCats - 12);
        browserCatScroll_ = std::clamp(browserCatScroll_, 0, maxOff);
        for (int r = 0; r < visibleCats; ++r) {
            int idx = browserCatScroll_ + r;
            if (idx >= numCats) break;
            float y = menuY + 2.0f + r * rowH;
            bool isBack = (browserCategories_[static_cast<size_t>(idx)] == L"<- BACK");
            bool act = (idx == hoveredCategory_ || (hoveredCategory_ < 0 && idx == selectedCategory_));
            if (act) {
                brush_->SetColor(toD2D(isBack ? th.border : th.accent));
                rt_->FillRectangle(D2D1::RectF(menuX + 2, y, menuX + menuW - 2, y + rowH - 1), brush_);
            }
            uint32_t tc = act ? (isBack ? contrastText(th.border) : 0xFFFFFFu) : (isBack ? th.accent : th.textPrimary);
            drawText(browserCategories_[static_cast<size_t>(idx)].c_str(), menuX + 10, y, menuW - 30, rowH, tc, 9.8f, act || isBack);
            if (!isBack) {
                drawText(L">", menuX + menuW - 20, y, 16, rowH, act ? 0xFFFFFFu : th.textMuted, 10.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
    }

    float footY = menuY + visibleCats * rowH + 6.0f;
    brush_->SetColor(toD2D(th.border, 0.5f));
    rt_->DrawLine(D2D1::Point2F(menuX + 6, footY - 3), D2D1::Point2F(menuX + menuW - 6, footY - 3), brush_, 1.0f);
#if WRECKAGE_CREATOR
    brush_->SetColor(toD2D(th.headerBg));
    rt_->FillRectangle(D2D1::RectF(menuX + 4, footY, menuX + menuW - 4, footY + 25), brush_);
    drawText(L"WRECKAGE - Init (Reset Kit)", menuX + 10, footY, menuW - 20, 25, th.textPrimary, 9.2f, true);

    brush_->SetColor(toD2D(th.border));
    rt_->FillRectangle(D2D1::RectF(menuX + 4, footY + 29, menuX + menuW - 4, footY + 54), brush_);
    drawText(L"Set Root Library Folder...", menuX + 10, footY + 29, menuW - 20, 25, contrastText(th.border), 9.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
#else
    brush_->SetColor(toD2D(th.border));
    rt_->FillRectangle(D2D1::RectF(menuX + 4, footY, menuX + menuW - 4, footY + 28), brush_);
    drawText(L"Set Root Library Folder...", menuX + 10, footY, menuW - 20, 28, contrastText(th.border), 9.2f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
#endif

    // Side Flyout Submenu (x:502..784) showing nested subfolders & .nm6 / .wav files
    if (numCats > 0 && !browserItems_.empty()) {
        int numItems = static_cast<int>(browserItems_.size());
        int visItems = std::min(16, numItems);
        float subX = menuX + menuW;
        float subY = menuY;
        float subW = 230.0f;
        float subH = visItems * rowH + 6.0f;

        brush_->SetColor(toD2D(th.panelBg));
        rt_->FillRectangle(D2D1::RectF(subX, subY, subX + subW, subY + subH), brush_);
        brush_->SetColor(toD2D(th.border));
        rt_->DrawRectangle(D2D1::RectF(subX, subY, subX + subW, subY + subH), brush_, 1.8f);

        int maxIOff = std::max(0, numItems - 16);
        browserItemScroll_ = std::clamp(browserItemScroll_, 0, maxIOff);
        for (int r = 0; r < visItems; ++r) {
            int idx = browserItemScroll_ + r;
            if (idx >= numItems) break;
            float y = subY + 3.0f + r * rowH;
            bool hov = (idx == hoveredItem_);
            bool isDir = (idx < static_cast<int>(browserItemIsDir_.size()) && browserItemIsDir_[static_cast<size_t>(idx)]);
            if (hov) {
                brush_->SetColor(toD2D(isDir ? th.accent : th.border));
                rt_->FillRectangle(D2D1::RectF(subX + 2, y, subX + subW - 2, y + rowH - 1), brush_);
            }
            uint32_t fg = hov ? (isDir ? 0xFFFFFFu : contrastText(th.border)) : (isDir ? th.accent : th.textPrimary);
            drawText(browserItems_[static_cast<size_t>(idx)].c_str(), subX + 10, y, subW - 28, rowH, fg, 9.6f, hov || isDir);
            if (isDir) {
                drawText(L">", subX + subW - 20, y, 16, rowH, hov ? 0xFFFFFFu : th.accent, 10.0f, true, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
    }
}

int WreckageWinView::hitTestPianoKeyMapNote(float lx, float ly) const {
    float pmX = 26.0f, pmY = 184.0f, pmW = 376.0f, pmH = 336.0f;
    if (lx < pmX || lx > pmX + pmW || ly < pmY || ly > pmY + pmH) return -1;

    float wKeyW = pmW / 7.0f;
    float bKeyW = wKeyW * 0.64f;
    float bKeyH = pmH * 0.50f;
    static const int kBlackSemis[5] = { 1, 3, 6, 8, 10 };
    static const int kBlackAfterWhiteIdx[5] = { 0, 1, 3, 4, 5 };
    static const int kWhiteSemis[7] = { 0, 2, 4, 5, 7, 9, 11 };

    if (ly <= pmY + bKeyH) {
        for (int bk = 0; bk < 5; ++bk) {
            float kx = pmX + (kBlackAfterWhiteIdx[bk] + 1) * wKeyW - bKeyW * 0.5f;
            if (lx >= kx && lx <= kx + bKeyW) return activeBank_ * 12 + kBlackSemis[bk];
        }
    }
    int wIdx = std::clamp(static_cast<int>((lx - pmX) / wKeyW), 0, 6);
    return activeBank_ * 12 + kWhiteSemis[wIdx];
}

void WreckageWinView::rescanCategoryItems(int catIdx) {
    browserItems_.clear();
    browserItemPaths_.clear();
    browserItemIsDir_.clear();
    if (catIdx < 0 || catIdx >= static_cast<int>(browserCatPaths_.size())) return;
    if (browserCatPaths_[static_cast<size_t>(catIdx)].empty()) return; // e.g. <- BACK

    std::error_code ec;
    std::filesystem::path scanDir(browserCatPaths_[static_cast<size_t>(catIdx)]);
    bool isCurrentSelf = (scanDir == std::filesystem::path(browserCurrentDir_));

    std::vector<std::pair<std::wstring, std::wstring>> subDirs;
    std::vector<std::pair<std::wstring, std::wstring>> files;
    for (const auto& entry : std::filesystem::directory_iterator(scanDir, ec)) {
        if (entry.is_directory()) {
            if (!isCurrentSelf) {
                subDirs.emplace_back(entry.path().filename().wstring(), entry.path().wstring());
            }
        } else if (isPresetExtW(entry.path())) {
            files.emplace_back(entry.path().stem().wstring(), entry.path().wstring());
        }
#if WRECKAGE_CREATOR
        else if (hasExtCI(entry.path(), L".wav")) {
            files.emplace_back(entry.path().filename().wstring(), entry.path().wstring());
        }
#endif
    }
    std::sort(subDirs.begin(), subDirs.end());
    std::sort(files.begin(), files.end());

    for (auto& d : subDirs) {
        browserItems_.push_back(d.first);
        browserItemPaths_.push_back(d.second);
        browserItemIsDir_.push_back(true);
    }
    for (auto& f : files) {
        browserItems_.push_back(f.first);
        browserItemPaths_.push_back(f.second);
        browserItemIsDir_.push_back(false);
    }
}

void WreckageWinView::rescanRootDirectory() {
    browserCategories_.clear();
    browserCatPaths_.clear();
    browserItems_.clear();
    browserItemPaths_.clear();
    browserItemIsDir_.clear();
    if (controller_->rootLibraryDir().empty()) return;

    std::error_code ec;
    std::filesystem::path rootPath(controller_->rootLibraryDir());
    if (browserCurrentDir_.empty() || !std::filesystem::exists(std::filesystem::path(browserCurrentDir_), ec)) {
        browserCurrentDir_ = rootPath.wstring();
    }
    std::filesystem::path curPath(browserCurrentDir_);

    if (curPath != rootPath && curPath.has_parent_path()) {
        browserCategories_.push_back(L"<- BACK");
        browserCatPaths_.push_back(L"");
    }

    bool hasDirectFiles = false;
    std::vector<std::pair<std::wstring, std::wstring>> subDirs;
    for (const auto& entry : std::filesystem::directory_iterator(curPath, ec)) {
        if (entry.is_directory()) {
            subDirs.emplace_back(entry.path().filename().wstring(), entry.path().wstring());
        } else if (isPresetExtW(entry.path())) {
            hasDirectFiles = true;
        }
#if WRECKAGE_CREATOR
        else if (hasExtCI(entry.path(), L".wav")) {
            hasDirectFiles = true;
        }
#endif
    }
    std::sort(subDirs.begin(), subDirs.end());

    // Show real folder name (actual folder name) if direct presets/wavs live here or no subfolders exist
    if (hasDirectFiles || subDirs.empty()) {
        std::wstring realName = curPath.filename().wstring();
        if (realName.empty()) realName = curPath.wstring();
        browserCategories_.push_back(realName);
        browserCatPaths_.push_back(curPath.wstring());
    }
    for (auto& d : subDirs) {
        browserCategories_.push_back(d.first);
        browserCatPaths_.push_back(d.second);
    }

    int firstValid = 0;
    if (!browserCategories_.empty() && browserCategories_[0] == L"<- BACK" && browserCategories_.size() > 1) {
        firstValid = 1;
    }
    selectedCategory_ = firstValid;
    hoveredCategory_ = firstValid;
    browserCatScroll_ = 0;
    browserItemScroll_ = 0;
    rescanCategoryItems(selectedCategory_);
}

void WreckageWinView::stepPreset(int delta) {
    if (controller_->rootLibraryDir().empty()) return;
    std::vector<std::filesystem::path> nm6Files;
    std::error_code ec;
    std::filesystem::path root(controller_->rootLibraryDir());
    for (auto it = std::filesystem::recursive_directory_iterator(root, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_directory(ec) && isPresetExtW(it->path())) {
            nm6Files.push_back(it->path());
        }
    }
    if (nm6Files.empty()) return;
    std::sort(nm6Files.begin(), nm6Files.end());
    int curIdx = -1;
    std::wstring curW = controller_->lastSavedNm6Path();
    for (int i = 0; i < static_cast<int>(nm6Files.size()); ++i) {
        if (nm6Files[static_cast<size_t>(i)].wstring() == curW) { curIdx = i; break; }
    }
    int nextIdx = (curIdx < 0) ? 0 : ((curIdx + delta + static_cast<int>(nm6Files.size())) % static_cast<int>(nm6Files.size()));
    const auto& chosen = nm6Files[static_cast<size_t>(nextIdx)];
    controller_->uiLoadNm6File(chosen.wstring());
    controller_->activePresetName() = toUtf8(chosen.stem().wstring());
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void WreckageWinView::onOleDragOver(LONG screenX, LONG screenY) {
    if (!hwnd_) return;
    POINT pt{ screenX, screenY };
    ScreenToClient(hwnd_, &pt);
    float lx = static_cast<float>(pt.x) / std::max(0.1f, uiScale_);
    float ly = static_cast<float>(pt.y) / std::max(0.1f, uiScale_);
    int newHov = selectedSlot_;
    if (activeTab_ == 0) {
        int hit = hitTestPianoKeyMapNote(lx, ly);
        if (hit >= 0) newHov = hit;
    }
    if (newHov != dropHoverSlot_) {
        dropHoverSlot_ = newHov;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WreckageWinView::onOleDragLeave() {
    if (dropHoverSlot_ != -1) {
        dropHoverSlot_ = -1;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WreckageWinView::onDropFilePaths(const std::vector<std::wstring>& paths, LONG screenX, LONG screenY) {
    if (!controller_ || paths.empty()) return;
    int targetSlot = selectedSlot_;
    if (hwnd_ && activeTab_ == 0) {
        POINT pt{ screenX, screenY };
        ScreenToClient(hwnd_, &pt);
        float lx = static_cast<float>(pt.x) / std::max(0.1f, uiScale_);
        float ly = static_cast<float>(pt.y) / std::max(0.1f, uiScale_);
        int hit = hitTestPianoKeyMapNote(lx, ly);
        if (hit >= 0) { targetSlot = hit; selectedSlot_ = hit; }
    }

    int wavLoadedCount = 0;
    for (const auto& path : paths) {
        std::filesystem::path fp(path);
        if (isPresetExtW(fp)) {
            controller_->uiLoadNm6File(path);
            controller_->activePresetName() = toUtf8(fp.stem().wstring());
            break;
        }
#if WRECKAGE_CREATOR
        else if (hasExtCI(fp, L".wav")) {
            controller_->uiLoadWavFile(targetSlot, path, 0);
            ++wavLoadedCount;
        }
#endif
    }
    dropHoverSlot_ = -1;
    if (wavLoadedCount > 0) {
        selectedVelLayer_ = 0;
        controller_->uiSelectSlot(targetSlot, 0);
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void WreckageWinView::onDropFiles(HDROP hDrop) {
    if (!hDrop || !controller_) return;
    POINT pt{};
    DragQueryPoint(hDrop, &pt);
    if (hwnd_) ClientToScreen(hwnd_, &pt);

    UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
    std::vector<std::wstring> paths;
    paths.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
        if (len == 0) continue;
        std::wstring path(len, L'\0');
        DragQueryFileW(hDrop, i, &path[0], len + 1);
        paths.push_back(std::move(path));
    }
    DragFinish(hDrop);
    onDropFilePaths(paths, pt.x, pt.y);
}

void WreckageWinView::onMouseHover(float lx, float ly) {
    if (!browserOpen_) return;
    int numCats = static_cast<int>(browserCategories_.size());
    int visibleCats = std::min(12, std::max(1, numCats));
    float menuX = 272.0f, menuY = 58.0f, menuW = 230.0f, rowH = 26.0f;

    bool changed = false;
    if (lx >= menuX && lx <= menuX + menuW && ly >= menuY + 2 && ly <= menuY + 2 + visibleCats * rowH) {
        int idx = browserCatScroll_ + static_cast<int>((ly - (menuY + 2.0f)) / rowH);
        if (idx >= 0 && idx < numCats && idx != hoveredCategory_) {
            hoveredCategory_ = idx;
            if (browserCategories_[static_cast<size_t>(idx)] != L"<- BACK") {
                selectedCategory_ = idx;
                browserItemScroll_ = 0;
                hoveredItem_ = -1;
                rescanCategoryItems(idx);
            }
            changed = true;
        }
    } else if (lx >= menuX + menuW && lx <= menuX + menuW + 230.0f && ly >= menuY + 3) {
        int numItems = static_cast<int>(browserItems_.size());
        int visItems = std::min(16, numItems);
        if (ly <= menuY + 3 + visItems * rowH) {
            int idx = browserItemScroll_ + static_cast<int>((ly - (menuY + 3.0f)) / rowH);
            if (idx >= 0 && idx < numItems && idx != hoveredItem_) {
                hoveredItem_ = idx;
                changed = true;
            }
        }
    }
    if (changed) InvalidateRect(hwnd_, nullptr, FALSE);
}

void WreckageWinView::onMouseDoubleClick(float lx, float ly) {
    if (browserOpen_ || settingsOpen_) return;
    dragTarget_ = 0;

    if (ly >= 636 && ly < 724 && lx >= 138 && lx <= 488) {
        controller_->uiSetParam(kParamPunishAmount, 0.0);
        controller_->uiSetParam(kParamPunishOn, 0.0);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    if (activeTab_ == 0) {
        if (ly >= 524 && ly <= 566) {
            if (lx >= 440 && lx <= 618) controller_->uiSetSlotProp(selectedSlot_, 0, 0, 0.75);
            else if (lx >= 634 && lx <= 812) controller_->uiSetSlotProp(selectedSlot_, 1, 0, 0.50);
        } else if (ly >= 574 && ly <= 616) {
            if (lx >= 436 && lx <= 560) controller_->uiSetSlotProp(selectedSlot_, 2, 0, 0.00);
            else if (lx >= 564 && lx <= 688) controller_->uiSetSlotProp(selectedSlot_, 3, 0, 1.00);
            else if (lx >= 692 && lx <= 816) controller_->uiSetSlotProp(selectedSlot_, 4, 0, 1.00);
        }
    } else if (activeTab_ == 1) {
        if (lx >= 32 && lx <= 808 && ly >= 156 && ly <= 358) {
            controller_->uiSetStageXY(selectedSlot_, 0.0f, 0.0f);
        } else if (ly >= 368 && ly <= 402) {
            if (lx >= 32 && lx <= 408) controller_->uiSetStageXY(selectedSlot_, 0.0f, controller_->slotMirror(selectedSlot_).stageY);
            else if (lx >= 432 && lx <= 808) controller_->uiSetStageXY(selectedSlot_, controller_->slotMirror(selectedSlot_).stageX, 0.0f);
        } else if (stageSubTab_ == 0 && lx >= 32 && lx <= 728 && ly >= 418 && ly <= 604) {
            int b = std::clamp(static_cast<int>((ly - 418.0f) / 44.0f), 0, 3);
            controller_->uiSetParam(kParamBusCloseGain + b, 0.75);
        } else if (stageSubTab_ == 1) {
            if (ly >= 422 && ly <= 460) {
                if (lx < 420) controller_->uiSetSlotProp(selectedSlot_, 0, 0, 0.75);
                else controller_->uiSetSlotProp(selectedSlot_, 1, 0, 0.50);
            } else if (ly >= 472 && ly <= 510) {
                if (lx < 288) controller_->uiSetSlotProp(selectedSlot_, 2, 0, 0.00);
                else if (lx < 553) controller_->uiSetSlotProp(selectedSlot_, 3, 0, 1.00);
                else controller_->uiSetSlotProp(selectedSlot_, 4, 0, 1.00);
            } else if (ly >= 522 && ly <= 560) {
                if (lx < 420) controller_->uiSetSlotProp(selectedSlot_, 10, 0, 0.50);
                else controller_->uiSetSlotProp(selectedSlot_, 11, 0, 0.50);
            }
        }
    } else if (activeTab_ == 2) {
        if (lx >= 212 && lx <= 558 && ly >= 140 && ly <= 280) {
            auto& pf = controller_->slotMirror(selectedSlot_).perf;
            pf.velCurveMin = 0.0f; pf.velCurveMax = 1.0f; pf.velCurveBend = 0.0f;
            controller_->uiSetPerfCfg(selectedSlot_);
        }
    } else if (activeTab_ == 3) {
        if (activeFxModule_ == 1) {
            if (ly >= 446 && ly <= 486) {
                int col = std::clamp(static_cast<int>((lx - 44.0f) / 256.0f), 0, 2);
                static const ParamID gIds[3] = { kParamEqLowGain, kParamEqMidGain, kParamEqHighGain };
                controller_->uiSetParam(gIds[col], 0.50);
            }
        } else if (activeFxModule_ == 0) {
            if (ly >= 394 && ly <= 436) controller_->uiSetParam(kParamFilterCutoff, 0.92);
            else if (ly >= 450 && ly <= 492) controller_->uiSetParam(kParamFilterRes, 0.15);
        } else if (activeFxModule_ == 2) {
            if (ly >= 454 && ly <= 494 && lx >= 436 && lx <= 792) controller_->uiSetParam(kParamCompMakeup, 0.50);
        } else if (activeFxModule_ == 3) {
            if (ly >= 396 && ly <= 436) controller_->uiSetParam(kParamSatWarmth, 0.50);
            else if (ly >= 452 && ly <= 492) controller_->uiSetParam(kParamSatMix, 0.00);
        } else if (activeFxModule_ == 4) {
            if (ly >= 452 && ly <= 492) controller_->uiSetParam(kParamDelayMix, 0.22);
        } else if (activeFxModule_ == 5) {
            if (ly >= 446 && ly <= 488 && lx >= 436) controller_->uiSetParam(kParamRevMix, 0.30);
        }
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void WreckageWinView::onMouseRightDown(float lx, float ly) {
    if (browserOpen_ || settingsOpen_) return;
    if (activeTab_ == 0) {
        // Right-click on SYNC button cycles 0.5x / 1x / 2x speed!
        if (ly >= 486 && ly <= 512 && lx >= 566 && lx <= 684) {
            auto& sl = controller_->slotMirror(selectedSlot_);
            controller_->uiSetSlotProp(selectedSlot_, 18, (sl.syncRateIdx + 1) % 3, 0.0);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        int hitKey = hitTestPianoKeyMapNote(lx, ly);
        if (hitKey >= 0) {
            selectedSlot_ = hitKey;
            startInlineRename();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
}

void WreckageWinView::onMouseDown(float lx, float ly) {
    if (renameEdit_) commitInlineRename();

    if (settingsOpen_) {
        if (lx < 140 || lx > 700 || ly < 120 || ly > 610 || (lx > 635 && ly < 162)) {
            settingsOpen_ = false; InvalidateRect(hwnd_, nullptr, FALSE); return;
        }
        if (ly >= 166 && ly <= 188 && lx >= 564 && lx <= 680) {
            int curTh = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamThemeIndex) * 9.0)), 0, 9);
            controller_->uiSetDefaultTheme(curTh);
        } else if (ly >= 194 && ly <= 384 && lx >= 160 && lx <= 680) {
            int col = std::clamp(static_cast<int>((lx - 160.0f) / 264.0f), 0, 1);
            int row = std::clamp(static_cast<int>((ly - 194.0f) / 38.0f), 0, 4);
            controller_->uiSetParam(kParamThemeIndex, (row * 2 + col) / 9.0);
        } else if (ly >= 394 && ly <= 416 && lx >= 564 && lx <= 680) {
            int curZ = std::clamp(static_cast<int>(std::round(controller_->getParamNormalized(kParamUiZoom) * 2.0)), 0, 2);
            controller_->uiSetDefaultZoom(curZ);
        } else if (ly >= 422 && ly <= 456 && lx >= 160 && lx <= 680) {
            applyZoomIndex(std::clamp(static_cast<int>((lx - 160.0f) / 176.0f), 0, 2));
        } else if (ly >= 500 && ly <= 534 && lx >= 160 && lx <= 680) {
            controller_->uiSetParam(kParamVelCurve, std::clamp(static_cast<int>((lx - 160.0f) / 176.0f), 0, 2) * 0.5);
        } else if (ly >= 550 && ly <= 590 && lx >= 160 && lx <= 680) {
            openRootFolderDialog();
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    if (browserOpen_) {
        int numCats = static_cast<int>(browserCategories_.size());
        int visibleCats = std::min(12, std::max(1, numCats));
        float menuX = 272.0f, menuY = 58.0f, menuW = 230.0f, rowH = 26.0f;
        float footY = menuY + visibleCats * rowH + 6.0f;
        float menuH = visibleCats * rowH + (WRECKAGE_CREATOR ? 64.0f : 38.0f);

        if (lx >= menuX && lx <= menuX + menuW && ly >= menuY && ly <= menuY + menuH) {
            bool handledFooter = false;
#if WRECKAGE_CREATOR
            if (ly >= footY && ly <= footY + 25) {
                controller_->uiResetKit();
                selectedRR_ = 0;
                browserOpen_ = false;
                handledFooter = true;
            } else if (ly >= footY + 29 && ly <= footY + 54) {
                openRootFolderDialog();
                handledFooter = true;
            }
#else
            if (ly >= footY && ly <= footY + 28) {
                openRootFolderDialog();
                handledFooter = true;
            }
#endif
            if (!handledFooter && numCats > 0 && ly >= menuY + 2 && ly <= menuY + 2 + visibleCats * rowH) {
                int idx = browserCatScroll_ + static_cast<int>((ly - (menuY + 2.0f)) / rowH);
                if (idx >= 0 && idx < numCats) {
                    if (browserCategories_[static_cast<size_t>(idx)] == L"<- BACK") {
                        std::filesystem::path cur(browserCurrentDir_);
                        std::filesystem::path root(controller_->rootLibraryDir());
                        if (cur != root && cur.has_parent_path()) browserCurrentDir_ = cur.parent_path().wstring();
                        else browserCurrentDir_ = root.wstring();
                        rescanRootDirectory();
                    } else {
                        selectedCategory_ = idx;
                        hoveredCategory_ = idx;
                        browserItemScroll_ = 0;
                        rescanCategoryItems(idx);
                    }
                }
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (numCats > 0 && !browserItems_.empty()) {
            int numItems = static_cast<int>(browserItems_.size());
            int visItems = std::min(16, numItems);
            float subX = menuX + menuW, subY = menuY, subW = 230.0f, subH = visItems * rowH + 6.0f;
            if (lx >= subX && lx <= subX + subW && ly >= subY && ly <= subY + subH) {
                int idx = browserItemScroll_ + static_cast<int>((ly - (subY + 3.0f)) / rowH);
                if (idx >= 0 && idx < numItems && idx < static_cast<int>(browserItemPaths_.size())) {
                    if (idx < static_cast<int>(browserItemIsDir_.size()) && browserItemIsDir_[static_cast<size_t>(idx)]) {
                        browserCurrentDir_ = browserItemPaths_[static_cast<size_t>(idx)];
                        rescanRootDirectory();
                    } else {
                        std::filesystem::path base(browserItemPaths_[static_cast<size_t>(idx)]);
                        if (isPresetExtW(base)) {
                            controller_->uiLoadNm6File(base.wstring());
                            controller_->activePresetName() = toUtf8(base.stem().wstring());
                            browserOpen_ = false;
                        } else if (hasExtCI(base, L".wav")) {
                            controller_->uiLoadWavFile(selectedSlot_, base.wstring(), 0);
                            controller_->uiSelectSlot(selectedSlot_, 0);
                            int note = controller_->slotMirror(selectedSlot_).midiNote;
                            activePressedNote_ = note;
                            controller_->uiTriggerNote(note, 0.9f, true);
                        }
                    }
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
        }
        browserOpen_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    // Header (y:0..68)
    if (ly < 68) {
        if (lx >= 272 && lx < 486) { rescanRootDirectory(); browserOpen_ = true; InvalidateRect(hwnd_, nullptr, FALSE); return; }
        if (lx >= 486 && lx < 508) { stepPreset(-1); return; }
        if (lx >= 508 && lx <= 530) { stepPreset(1); return; }
        #if WRECKAGE_CREATOR
        if (lx >= 536 && lx <= 576) { openExportNm6Dialog(false); return; }
#endif
        if (lx >= 580 && lx <= 612) {
            bool cur = controller_->getParamNormalized(kParamLockFx) >= 0.5;
            controller_->uiSetParam(kParamLockFx, cur ? 0.0 : 1.0);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (lx >= 756 && lx <= 788) { controller_->uiPanic(); activePressedNote_ = -1; InvalidateRect(hwnd_, nullptr, FALSE); return; }
        if (lx >= 792 && lx <= 828) { settingsOpen_ = !settingsOpen_; InvalidateRect(hwnd_, nullptr, FALSE); return; }
        return;
    }

    // Tabs (y:68..106)
    if (ly >= 68 && ly < 106) {
#if WRECKAGE_CREATOR
        activeTab_ = std::clamp(static_cast<int>(lx / 210.0f), 0, 3);
#else
        activeTab_ = 1 + std::clamp(static_cast<int>(lx / 280.0f), 0, 2);
#endif
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    // PUNISH Bar (y:636..724)
    if (ly >= 636 && ly < 724) {
        if (lx >= 18 && lx <= 126) {
            bool on = controller_->getParamNormalized(kParamPunishOn) >= 0.5;
            controller_->uiSetParam(kParamPunishOn, on ? 0.0 : 1.0);
        } else if (lx >= 138 && lx <= 488) {
            dragTarget_ = 2;
            float pv = std::clamp((lx - 138.0f) / 350.0f, 0.0f, 1.0f);
            controller_->uiSetParam(kParamPunishAmount, pv);
            controller_->uiSetParam(kParamPunishOn, pv > 0.005f ? 1.0 : 0.0);
        } else if (lx >= 506 && lx <= 830) {
            int m = std::clamp(static_cast<int>((lx - 506.0f) / 108.0f), 0, 2);
            controller_->uiSetParam(kParamPunishMode, m * 0.5);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    // Velocity-Sensitive 3-Octave Keyboard (y:724..840)
    if (ly >= 724) {
        if (lx < 38) { keyboardOctaveOffset_ = std::max(-2, keyboardOctaveOffset_ - 1); InvalidateRect(hwnd_, nullptr, FALSE); return; }
        if (lx > 802) { keyboardOctaveOffset_ = std::min(3, keyboardOctaveOffset_ + 1); InvalidateRect(hwnd_, nullptr, FALSE); return; }
        static const int kWhiteOffsets[7] = { 0, 2, 4, 5, 7, 9, 11 };
        static const bool kHasBlackAfter[7] = { true, true, false, true, true, true, false };
        float kbX = 42.0f, whiteW = 36.0f, kbY = 732.0f;
        int note = -1;
        float vel = 0.90f;
        if (ly >= kbY && ly <= kbY + 58.0f) {
            for (int oct = 0; oct < 3 && note < 0; ++oct) {
                for (int k = 0; k < 7; ++k) {
                    if (!kHasBlackAfter[k]) continue;
                    float kx = kbX + (oct * 7 + k + 1) * whiteW - 11.0f;
                    if (lx >= kx && lx <= kx + 22.0f) {
                        note = kBaseMidiNote + (oct + keyboardOctaveOffset_) * 12 + kWhiteOffsets[k] + 1;
                        vel = std::clamp(0.20f + ((ly - kbY) / 58.0f) * 0.80f, 0.15f, 1.0f);
                        break;
                    }
                }
            }
        }
        if (note < 0) {
            int wIdx = std::clamp(static_cast<int>((lx - kbX) / whiteW), 0, 20);
            note = kBaseMidiNote + ((wIdx / 7) + keyboardOctaveOffset_) * 12 + kWhiteOffsets[wIdx % 7];
            vel = std::clamp(0.20f + ((ly - kbY) / 98.0f) * 0.80f, 0.15f, 1.0f);
        }
        activePressedNote_ = note;
        for (int s = 0; s < kTotalSlots; ++s) {
            if (controller_->slotMirror(s).midiNote == note) {
                selectedSlot_ = s;
                activeBank_ = s / 12;
                selectedRR_ = 0;
                controller_->uiSelectSlot(selectedSlot_, selectedVelLayer_);
                break;
            }
        }
        controller_->uiTriggerNote(note, vel, true);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    // TAB 0: SOURCE
    if (activeTab_ == 0) {
        if (ly >= 150 && ly <= 176 && lx >= 26 && lx <= 400) {
            activeBank_ = std::clamp(static_cast<int>((lx - 26.0f) / 126.0f), 0, 2);
            selectedSlot_ = activeBank_ * 12 + (selectedSlot_ % 12);
            selectedRR_ = 0;
            controller_->uiSelectSlot(selectedSlot_, selectedVelLayer_);
        } else if (int hitKey = hitTestPianoKeyMapNote(lx, ly); hitKey >= 0) {
            selectedSlot_ = hitKey;
            selectedRR_ = 0;
            int note = controller_->slotMirror(selectedSlot_).midiNote;
            activePressedNote_ = note;
            float vel = std::clamp(0.22f + ((ly - 184.0f) / 372.0f) * 0.78f, 0.18f, 1.0f);
            controller_->uiSelectSlot(selectedSlot_, selectedVelLayer_);
            controller_->uiTriggerNote(note, vel, true);
        } else if (lx >= 26 && lx <= 402 && ly >= 528 && ly <= 558) {
            const auto& curSl = controller_->slotMirror(selectedSlot_);
            if (lx <= 210) {
                if (curSl.hasAnySample() && curSl.linkedSourceSlot < 0) {
                    linkSourceSlot_ = (linkSourceSlot_ == selectedSlot_) ? -1 : selectedSlot_;
                }
            } else if (lx >= 218) {
                if (curSl.linkedSourceSlot >= 0) {
                    controller_->uiUnlinkSlot(selectedSlot_);
                } else if (linkSourceSlot_ >= 0 && linkSourceSlot_ != selectedSlot_) {
                    controller_->uiLinkSlot(selectedSlot_, linkSourceSlot_);
                }
            }
        } else if (lx >= 16 && lx <= 412 && ly >= 568 && ly <= 610) {
            if (lx >= 26 && lx <= 116) { openLoadWavDialog(); return; }
            else if (lx >= 122 && lx <= 212) { openExportNm6Dialog(true); return; }
            else if (lx >= 218 && lx <= 308) { controller_->uiClearSlot(selectedSlot_); selectedRR_ = 0; }
            else if (lx >= 314 && lx <= 402) { controller_->uiResetKit(); selectedRR_ = 0; }
        } else if (ly >= 124 && ly <= 146) {
            auto& sl = controller_->slotMirror(selectedSlot_);
            if (lx >= 466 && lx <= 754) {
                int r = std::clamp(static_cast<int>((lx - 466.0f) / 32.0f), 0, kMaxRoundRobins - 1);
                if (r < sl.rrCountInLayer(0)) {
                    selectedRR_ = r;
                    controller_->uiRequestWave(selectedSlot_, 0, selectedRR_);
                }
            } else if (lx >= 758 && lx <= 812 && sl.rrCountInLayer(0) > 0) {
                controller_->uiDeleteWaveItem(selectedSlot_, 0, selectedRR_);
                selectedRR_ = std::max(0, selectedRR_ - 1);
            }
        } else if (lx >= 440 && lx <= 812 && ly >= 152 && ly <= 418) {
            // Full-Width Wave Editor + Footer buttons (TRIM / NORM / RST)
            if (ly >= 396) {
                if (lx >= 678 && lx <= 718) controller_->uiAutoTrimWave(selectedSlot_, 0, selectedRR_);
                else if (lx >= 721 && lx <= 761) controller_->uiAutoNormWave(selectedSlot_, 0, selectedRR_);
                else if (lx >= 764 && lx <= 808) controller_->uiResetWaveTrim(selectedSlot_, 0, selectedRR_);
            } else {
                auto& sl = controller_->slotMirror(selectedSlot_);
                auto& rrs = sl.velLayers[0].rrs;
                if (selectedRR_ >= 0 && selectedRR_ < static_cast<int>(rrs.size())) {
                    const auto& wi = rrs[static_cast<size_t>(selectedRR_)];
                    float wx = 440.0f, ww = 372.0f;
                    float xStart = wx + wi.startNorm * ww;
                    float xEnd   = wx + wi.endNorm * ww;
                    float regW   = std::max(4.0f, xEnd - xStart);
                    float xFI    = xStart + wi.fadeInNorm * regW;
                    float xFO    = xEnd - wi.fadeOutNorm * regW;

                    if (ly <= 176.0f && std::fabs(lx - xFI) <= 12.0f) dragTarget_ = 52;
                    else if (ly <= 176.0f && std::fabs(lx - xFO) <= 12.0f) dragTarget_ = 53;
                    else if (std::fabs(lx - xStart) <= std::fabs(lx - xEnd)) dragTarget_ = 50;
                    else dragTarget_ = 51;
                    onMouseMove(lx, ly);
                }
            }
        } else if (ly >= 427 && ly <= 445 && lx >= 496 && lx <= 808) {
            int c = std::clamp(static_cast<int>((lx - 496.0f) / 26.0f), 0, kNumKeyColors - 1);
            controller_->uiSetKeyColor(selectedSlot_, kStudioKeyColors[c]);
        } else if (ly >= 454 && ly <= 480 && lx >= 440 && lx <= 812) {
            int g = std::clamp(static_cast<int>((lx - 440.0f) / 126.0f), 0, 2);
            auto& sl = controller_->slotMirror(selectedSlot_);
            if (g == 0) controller_->uiSetSlotProp(selectedSlot_, 12, sl.fakeRR ? 0 : 1, 0.0);
            else if (g == 1) controller_->uiSetSlotProp(selectedSlot_, 13, sl.fakeVel ? 0 : 1, 0.0);
            else {
                bool cur = controller_->getParamNormalized(kParamGlobalFakeMic) >= 0.5;
                controller_->uiSetParam(kParamGlobalFakeMic, cur ? 0.0 : 1.0);
            }
        } else if (ly >= 486 && ly <= 512 && lx >= 440 && lx <= 812) {
            int d = std::clamp(static_cast<int>((lx - 440.0f) / 126.0f), 0, 2);
            auto& sl = controller_->slotMirror(selectedSlot_);
            if (d == 0) controller_->uiSetSlotProp(selectedSlot_, 16, (static_cast<int>(sl.loopMode) + 1) % 4, 0.0);
            else if (d == 1) controller_->uiSetSlotProp(selectedSlot_, 17, (sl.syncBarIdx + 1) % 5, 0.0);
            else controller_->uiSetSlotProp(selectedSlot_, 7, sl.reverse ? 0 : 1, 0.0);
        } else if (ly >= 524 && ly <= 566) {
            if (lx >= 436 && lx <= 622) { dragTarget_ = 20; controller_->uiSetSlotProp(selectedSlot_, 0, 0, std::clamp((lx - 440.0f) / 178.0f, 0.0f, 1.0f)); }
            else if (lx >= 630 && lx <= 816) { dragTarget_ = 21; controller_->uiSetSlotProp(selectedSlot_, 1, 0, std::clamp((lx - 634.0f) / 178.0f, 0.0f, 1.0f)); }
        } else if (ly >= 574 && ly <= 616) {
            if (lx >= 436 && lx <= 560) { dragTarget_ = 22; controller_->uiSetSlotProp(selectedSlot_, 2, 0, std::clamp((lx - 440.0f) / 116.0f, 0.0f, 1.0f)); }
            else if (lx >= 564 && lx <= 688) { dragTarget_ = 23; controller_->uiSetSlotProp(selectedSlot_, 3, 0, std::clamp((lx - 568.0f) / 116.0f, 0.0f, 1.0f)); }
            else if (lx >= 692 && lx <= 816) { dragTarget_ = 24; controller_->uiSetSlotProp(selectedSlot_, 4, 0, std::clamp((lx - 696.0f) / 116.0f, 0.0f, 1.0f)); }
        }
    }
    // TAB 1: STAGE & MIX
    else if (activeTab_ == 1) {
        if (ly >= 122 && ly <= 148) {
            auto& sl = controller_->slotMirror(selectedSlot_);
            if (lx >= 202 && lx <= 226) controller_->uiSetSlotProp(selectedSlot_, 14, sl.muted ? 0 : 1, 0.0);
            else if (lx >= 230 && lx <= 254) controller_->uiSetSlotProp(selectedSlot_, 15, sl.soloed ? 0 : 1, 0.0);
            else if (lx >= 262 && lx <= 386) {
                activeBank_ = std::clamp(static_cast<int>((lx - 262.0f) / 42.0f), 0, 2);
                selectedSlot_ = activeBank_ * 12 + (selectedSlot_ % 12);
                selectedRR_ = 0;
                controller_->uiSelectSlot(selectedSlot_, selectedVelLayer_);
            } else if (lx >= 394 && lx <= 484) {
                bool cur = controller_->getParamNormalized(kParamStageOn) >= 0.5;
                controller_->uiSetParam(kParamStageOn, cur ? 0.0 : 1.0);
            } else if (lx >= 490 && lx <= 558) stageGridSnap_ = !stageGridSnap_;
            else if (lx >= 564 && lx <= 646) followMidi_ = !followMidi_;
            else if (lx >= 652 && lx <= 724) controller_->uiResetStage();
            else if (lx >= 730 && lx <= 770) stageSubTab_ = 0;
            else if (lx >= 772 && lx <= 812) stageSubTab_ = 1;
        } else if (lx >= 32 && lx <= 808 && ly >= 156 && ly <= 358) {
            if (controller_->getParamNormalized(kParamStageOn) >= 0.5) {
                auto screenToStage = [&](float px, float py, float& sx, float& sy) {
                    float ny = std::clamp((330.0f - py) / 150.0f, 0.0f, 1.0f);
                    float halfW = 356.0f - ny * 124.0f;
                    float nx = std::clamp((px - 420.0f) / halfW, -1.0f, 1.0f);
                    if (stageGridSnap_) { nx = std::round(nx * 4.0f) / 4.0f; ny = std::round(ny * 4.0f) / 4.0f; }
                    sx = nx; sy = ny;
                };
                auto stageToScreen = [](float sx, float sy, float& outX, float& outY) {
                    float halfW = 356.0f - sy * 124.0f;
                    outX = 420.0f + sx * halfW;
                    outY = 330.0f - sy * 150.0f;
                };
                int hitSlot = -1;
                float bestDist2 = 24.0f * 24.0f;
                // Prioritize currently selected dot when multiple drums share the exact same (X, Y) spot!
                if (selectedSlot_ >= activeBank_ * 12 && selectedSlot_ < (activeBank_ + 1) * 12) {
                    const auto& selSl = controller_->slotMirror(selectedSlot_);
                    if (selSl.hasAnySample()) {
                        float spx, spy; stageToScreen(selSl.stageX, selSl.stageY, spx, spy);
                        float sd2 = (spx - lx) * (spx - lx) + (spy - ly) * (spy - ly);
                        if (sd2 <= bestDist2) { hitSlot = selectedSlot_; bestDist2 = sd2; }
                    }
                }
                if (hitSlot < 0) {
                    for (int i = 0; i < 12; ++i) {
                        int sIdx = activeBank_ * 12 + i;
                        const auto& sl = controller_->slotMirror(sIdx);
                        if (!sl.hasAnySample()) continue;
                        float px, py; stageToScreen(sl.stageX, sl.stageY, px, py);
                        float d2 = (px - lx) * (px - lx) + (py - ly) * (py - ly);
                        if (d2 < bestDist2) { bestDist2 = d2; hitSlot = sIdx; }
                    }
                }
                if (hitSlot >= 0) {
                    selectedSlot_ = hitSlot;
                    int note = controller_->slotMirror(selectedSlot_).midiNote;
                    activePressedNote_ = note;
                    controller_->uiSelectSlot(selectedSlot_, selectedVelLayer_);
                    controller_->uiTriggerNote(note, 0.85f, true);
                    dragTarget_ = 1;
                    float nx, ny; screenToStage(lx, ly, nx, ny);
                    controller_->uiSetStageXY(selectedSlot_, nx, ny);
                } else if (controller_->slotMirror(selectedSlot_).hasAnySample()) {
                    dragTarget_ = 1;
                    float nx, ny; screenToStage(lx, ly, nx, ny);
                    controller_->uiSetStageXY(selectedSlot_, nx, ny);
                }
            }
        } else if (ly >= 368 && ly <= 402) {
            if (lx >= 32 && lx <= 408) {
                dragTarget_ = 60;
                float nx = std::clamp((lx - 32.0f) / 376.0f, 0.0f, 1.0f) * 2.0f - 1.0f;
                controller_->uiSetStageXY(selectedSlot_, nx, controller_->slotMirror(selectedSlot_).stageY);
            } else if (lx >= 432 && lx <= 808) {
                dragTarget_ = 61;
                float ny = std::clamp((lx - 432.0f) / 376.0f, 0.0f, 1.0f);
                controller_->uiSetStageXY(selectedSlot_, controller_->slotMirror(selectedSlot_).stageX, ny);
            }
        } else if (stageSubTab_ == 0 && ly >= 418 && ly <= 604) {
            if (lx >= 32 && lx <= 728) {
                int b = std::clamp(static_cast<int>((ly - 418.0f) / 44.0f), 0, 3);
                dragTarget_ = 10 + b;
                controller_->uiSetParam(kParamBusCloseGain + b, std::clamp((lx - 32.0f) / 696.0f, 0.0f, 1.0f));
            } else if (lx >= 738 && lx <= 808) {
                int b = std::clamp(static_cast<int>((ly - 418.0f) / 44.0f), 0, 3);
                bool byp = controller_->getParamNormalized(kParamBusCloseBypass + b) >= 0.5;
                controller_->uiSetParam(kParamBusCloseBypass + b, byp ? 0.0 : 1.0);
            }
        } else if (stageSubTab_ == 1) {
            auto& sl = controller_->slotMirror(selectedSlot_);
            if (ly >= 422 && ly <= 460) {
                if (lx < 420) { dragTarget_ = 30; controller_->uiSetSlotProp(selectedSlot_, 0, 0, std::clamp((lx - 32.0f) / 376.0f, 0.0f, 1.0f)); }
                else { dragTarget_ = 31; controller_->uiSetSlotProp(selectedSlot_, 1, 0, std::clamp((lx - 432.0f) / 376.0f, 0.0f, 1.0f)); }
            } else if (ly >= 472 && ly <= 510) {
                if (lx < 288) { dragTarget_ = 32; controller_->uiSetSlotProp(selectedSlot_, 2, 0, std::clamp((lx - 32.0f) / 246.0f, 0.0f, 1.0f)); }
                else if (lx < 553) { dragTarget_ = 33; controller_->uiSetSlotProp(selectedSlot_, 3, 0, std::clamp((lx - 297.0f) / 246.0f, 0.0f, 1.0f)); }
                else { dragTarget_ = 36; controller_->uiSetSlotProp(selectedSlot_, 4, 0, std::clamp((lx - 562.0f) / 246.0f, 0.0f, 1.0f)); }
            } else if (ly >= 522 && ly <= 560) {
                if (lx < 420) { dragTarget_ = 34; controller_->uiSetSlotProp(selectedSlot_, 10, 0, std::clamp((lx - 32.0f) / 376.0f, 0.0f, 1.0f)); }
                else { dragTarget_ = 35; controller_->uiSetSlotProp(selectedSlot_, 11, 0, std::clamp((lx - 432.0f) / 376.0f, 0.0f, 1.0f)); }
            } else if (ly >= 578 && ly <= 608) {
                if (lx >= 32 && lx <= 280) controller_->uiSetSlotProp(selectedSlot_, 7, sl.reverse ? 0 : 1, 0.0);
                else if (lx >= 296 && lx <= 544) controller_->uiSetSlotProp(selectedSlot_, 14, sl.muted ? 0 : 1, 0.0);
                else if (lx >= 560 && lx <= 808) controller_->uiSetSlotProp(selectedSlot_, 15, sl.soloed ? 0 : 1, 0.0);
            }
        }
    }
    // TAB 2: PERFORM (FIXED left-column ly bounds so CRESC, SWELL 1/4, ROLL, REPEAT all click cleanly!)
    else if (activeTab_ == 2) {
        auto& pf = controller_->slotMirror(selectedSlot_).perf;
        if (lx >= 28 && lx <= 194 && ly >= 150 && ly <= 256) {
            if (ly <= 198) {
                bool cur = controller_->getParamNormalized(kParamGlobalRR) >= 0.5;
                controller_->uiSetParam(kParamGlobalRR, cur ? 0.0 : 1.0);
            } else if (ly >= 208) {
                bool cur = controller_->getParamNormalized(kParamGlobalVelRand) >= 0.5;
                controller_->uiSetParam(kParamGlobalVelRand, cur ? 0.0 : 1.0);
            }
        } else if (lx >= 210 && lx <= 232 && ly >= 142 && ly <= 258) {
            dragTarget_ = 140; onMouseMove(lx, ly);
        } else if (lx >= 542 && lx <= 564 && ly >= 142 && ly <= 258) {
            dragTarget_ = 141; onMouseMove(lx, ly);
        } else if (lx >= 228 && lx <= 544 && ly >= 258 && ly <= 284) {
            dragTarget_ = 142; onMouseMove(lx, ly);
        } else if (lx >= 576 && lx <= 810 && ly >= 144 && ly <= 256) {
            if (ly <= 206) {
                pf.voiceCancel = !pf.voiceCancel;
                controller_->uiSetPerfCfg(selectedSlot_);
            } else if (ly >= 216) {
                pf.velCurveMin = 0.0f; pf.velCurveMax = 1.0f; pf.velCurveBend = 0.0f;
                controller_->uiSetPerfCfg(selectedSlot_);
            }
        } else if (ly >= 308 && ly <= 338) {
            if (lx >= 326 && lx <= 522) { pf.perfOn = !pf.perfOn; controller_->uiSetPerfCfg(selectedSlot_); }
            else if (lx >= 530 && lx <= 628) {
                int nextCg = (controller_->slotMirror(selectedSlot_).chokeGroup + 1) % 5;
                controller_->uiSetSlotProp(selectedSlot_, 20, nextCg, 0.0);
            }
            else if (lx >= 636 && lx <= 718) controller_->uiCopySlotPerf(selectedSlot_);
            else if (lx >= 726 && lx <= 808) controller_->uiPasteSlotPerf(selectedSlot_);
        } else if (ly >= 352 && ly <= 392 && lx >= 30 && lx <= 808) {
            int m = std::clamp(static_cast<int>((lx - 30.0f) / 156.0f), 0, 4);
            pf.perfMode = static_cast<PerfMode>(m);
            controller_->uiSetPerfCfg(selectedSlot_);
        } else if (lx >= 576 && lx <= 800 && ly >= 464 && ly <= 586) {
            if (ly < 525) { dragTarget_ = 145; onMouseMove(lx, ly); }
            else { dragTarget_ = 146; onMouseMove(lx, ly); }
        } else if (lx >= 30 && lx <= 554 && ly >= 408 && ly <= 612) {
            if (pf.perfMode == PerfMode::Cresc || pf.perfMode == PerfMode::Swell) {
                if (ly >= 438 && ly <= 470 && lx >= 44 && lx <= 540) {
                    pf.perfLengthIdx = std::clamp(static_cast<int>((lx - 44.0f) / 124.0f), 0, 3);
                    controller_->uiSetPerfCfg(selectedSlot_);
                } else if (ly >= 492 && ly <= 536) { dragTarget_ = 143; onMouseMove(lx, ly); }
                else if (ly >= 552 && ly <= 596) { dragTarget_ = 144; onMouseMove(lx, ly); }
            } else if (pf.perfMode == PerfMode::Flam) {
                if (ly >= 460 && ly <= 506) { dragTarget_ = 144; onMouseMove(lx, ly); }
                else if (ly >= 534 && ly <= 580) { dragTarget_ = 143; onMouseMove(lx, ly); }
            } else if (pf.perfMode == PerfMode::Roll) {
                if (lx >= 44 && lx <= 218 && ly >= 456 && ly <= 504) {
                    pf.perfRollSource = (pf.perfRollSource == 0) ? 1 : 0;
                    controller_->uiSetPerfCfg(selectedSlot_);
                } else if (lx >= 234 && lx <= 540 && ly >= 454 && ly <= 504) {
                    dragTarget_ = 147; onMouseMove(lx, ly);
                }
            } else {
                // REPEAT
                if (lx >= 44 && lx <= 208) {
                    if (ly >= 430 && ly <= 472) {
                        int rIdx = (static_cast<int>(std::round(pf.perfRate * 5.0f)) + 1) % 6;
                        pf.perfRate = rIdx / 5.0f;
                        controller_->uiSetPerfCfg(selectedSlot_);
                    } else if (ly >= 484 && ly <= 526) {
                        pf.perfLengthIdx = (pf.perfLengthIdx + 1) % 6;
                        controller_->uiSetPerfCfg(selectedSlot_);
                    } else if (ly >= 538 && ly <= 580) {
                        pf.perfRepeatLoop = !pf.perfRepeatLoop;
                        controller_->uiSetPerfCfg(selectedSlot_);
                    }
                } else if (lx >= 224 && lx <= 536) {
                    if (ly >= 430 && ly <= 472) {
                        pf.perfRepeatAccent = (pf.perfRepeatAccent + 1) % 5;
                        controller_->uiSetPerfCfg(selectedSlot_);
                    } else if (ly >= 492 && ly <= 532) {
                        dragTarget_ = 148; onMouseMove(lx, ly);
                    } else if (ly >= 548 && ly <= 582) {
                        pf.perfRepeatRamp = !pf.perfRepeatRamp;
                        controller_->uiSetPerfCfg(selectedSlot_);
                    }
                }
            }
        }
    }
    // TAB 3: MASTER FX
    else if (activeTab_ == 3) {
        static const ParamID modOnIds[6] = { kParamFilterOn, kParamEqOn, kParamCompOn, kParamSatOn, kParamDelayOn, kParamRevOn };
        if (ly >= 128 && ly <= 202 && lx >= 28 && lx <= 812) {
            int m = std::clamp(static_cast<int>((lx - 28.0f) / 131.0f), 0, 5);
            float bx = 28.0f + m * 131.0f;
            float ledX = bx + 123.0f - 16.0f, ledY = 128.0f + 14.0f;
            if ((lx - ledX) * (lx - ledX) + (ly - ledY) * (ly - ledY) <= 13.0f * 13.0f) {
                bool cur = controller_->getParamNormalized(modOnIds[m]) >= 0.5;
                controller_->uiSetParam(modOnIds[m], cur ? 0.0 : 1.0);
            } else {
                activeFxModule_ = m;
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (ly >= 548 && ly <= 594) {
            if (lx >= 44 && lx <= 400) {
                bool mb = controller_->getParamNormalized(kParamMonoBass) >= 0.5;
                controller_->uiSetParam(kParamMonoBass, mb ? 0.0 : 1.0);
            } else if (lx >= 436 && lx <= 792) {
                bool lim = controller_->getParamNormalized(kParamLimiterOn) >= 0.5;
                controller_->uiSetParam(kParamLimiterOn, lim ? 0.0 : 1.0);
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (activeFxModule_ == 0) {
            if (ly >= 244 && ly <= 272 && lx >= 44 && lx <= 796) {
                int t = std::clamp(static_cast<int>((lx - 44.0f) / 94.0f), 0, 7);
                controller_->uiSetParam(kParamFilterType, t / 7.0);
            } else if (ly >= 394 && ly <= 436 && lx >= 44 && lx <= 792) {
                dragTarget_ = 70;
                controller_->uiSetParam(kParamFilterCutoff, std::clamp((lx - 44.0f) / 748.0f, 0.0f, 1.0f));
            } else if (ly >= 450 && ly <= 492 && lx >= 44 && lx <= 792) {
                dragTarget_ = 71;
                controller_->uiSetParam(kParamFilterRes, std::clamp((lx - 44.0f) / 748.0f, 0.0f, 1.0f));
            }
        } else if (activeFxModule_ == 1) {
            if (ly >= 244 && ly <= 366 && lx >= 44 && lx <= 792) {
                float lf = static_cast<float>(controller_->getParamNormalized(kParamEqLowFreq));
                float lg = static_cast<float>(controller_->getParamNormalized(kParamEqLowGain));
                float mf = static_cast<float>(controller_->getParamNormalized(kParamEqMidFreq));
                float mg = static_cast<float>(controller_->getParamNormalized(kParamEqMidGain));
                float hf = static_cast<float>(controller_->getParamNormalized(kParamEqHighFreq));
                float hg = static_cast<float>(controller_->getParamNormalized(kParamEqHighGain));
                float nx[3] = { 44.0f + (0.06f + lf * 0.24f) * 748.0f, 44.0f + (0.34f + mf * 0.32f) * 748.0f, 44.0f + (0.70f + hf * 0.24f) * 748.0f };
                float ny[3] = { 244.0f + (1.0f - lg) * 122.0f, 244.0f + (1.0f - mg) * 122.0f, 244.0f + (1.0f - hg) * 122.0f };
                int bestB = 0; float bestD2 = 1e18f;
                for (int b = 0; b < 3; ++b) {
                    float d2 = (lx - nx[b]) * (lx - nx[b]) + (ly - ny[b]) * (ly - ny[b]);
                    if (d2 < bestD2) { bestD2 = d2; bestB = b; }
                }
                dragTarget_ = 80 + bestB;
                onMouseMove(lx, ly);
            } else if (ly >= 388 && ly <= 424) {
                int col = std::clamp(static_cast<int>((lx - 44.0f) / 256.0f), 0, 2);
                dragTarget_ = 83 + col; onMouseMove(lx, ly);
            } else if (ly >= 446 && ly <= 482) {
                int col = std::clamp(static_cast<int>((lx - 44.0f) / 256.0f), 0, 2);
                dragTarget_ = 86 + col; onMouseMove(lx, ly);
            }
        } else if (activeFxModule_ == 2) {
            if (ly >= 346 && ly <= 492) {
                int row = std::clamp(static_cast<int>((ly - 346.0f) / 54.0f), 0, 2);
                int col = (lx < 420.0f) ? 0 : 1;
                dragTarget_ = 90 + row * 2 + col; onMouseMove(lx, ly);
            }
        } else if (activeFxModule_ == 3) {
            if (ly >= 220 && ly <= 244 && lx >= 456 && lx <= 796) {
                int sm = std::clamp(static_cast<int>((lx - 456.0f) / 85.0f), 0, 3);
                controller_->uiSetParam(kParamSatMode, sm / 3.0);
            } else if (ly >= 340 && ly <= 492 && lx >= 44 && lx <= 792) {
                int row = std::clamp(static_cast<int>((ly - 340.0f) / 56.0f), 0, 2);
                dragTarget_ = 100 + row; onMouseMove(lx, ly);
            }
        } else if (activeFxModule_ == 4) {
            if (ly >= 220 && ly <= 244 && lx >= 496 && lx <= 796) {
                int dm = std::clamp(static_cast<int>((lx - 496.0f) / 100.0f), 0, 2);
                controller_->uiSetParam(kParamDelayMode, dm * 0.5);
            } else if (ly >= 342 && ly <= 492) {
                int row = std::clamp(static_cast<int>((ly - 342.0f) / 54.0f), 0, 2);
                int col = (lx < 420.0f) ? 0 : 1;
                dragTarget_ = (row == 2) ? 114 : (110 + row * 2 + col);
                onMouseMove(lx, ly);
            }
        } else if (activeFxModule_ == 5) {
            if (ly >= 220 && ly <= 244 && lx >= 520 && lx <= 792) {
                int rm = std::clamp(static_cast<int>((lx - 520.0f) / 90.0f), 0, 2);
                controller_->uiSetParam(kParamRevMode, rm * 0.5);
            } else if (ly >= 338 && ly <= 488) {
                int row = std::clamp(static_cast<int>((ly - 338.0f) / 54.0f), 0, 2);
                int col = (lx < 420.0f) ? 0 : 1;
                dragTarget_ = 120 + row * 2 + col; onMouseMove(lx, ly);
            }
        }
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void WreckageWinView::onMouseMove(float lx, float ly) {
    if (dragTarget_ == 0) return;

    if (dragTarget_ == 1) {
        float ny = std::clamp((330.0f - ly) / 150.0f, 0.0f, 1.0f);
        float halfW = 356.0f - ny * 124.0f;
        float nx = std::clamp((lx - 420.0f) / halfW, -1.0f, 1.0f);
        if (stageGridSnap_) { nx = std::round(nx * 4.0f) / 4.0f; ny = std::round(ny * 4.0f) / 4.0f; }
        controller_->uiSetStageXY(selectedSlot_, nx, ny);
    } else if (dragTarget_ == 2) {
        float pv = std::clamp((lx - 138.0f) / 350.0f, 0.0f, 1.0f);
        controller_->uiSetParam(kParamPunishAmount, pv);
        controller_->uiSetParam(kParamPunishOn, pv > 0.005f ? 1.0 : 0.0);
    } else if (dragTarget_ >= 10 && dragTarget_ <= 13) {
        controller_->uiSetParam(kParamBusCloseGain + (dragTarget_ - 10), std::clamp((lx - 32.0f) / 696.0f, 0.0f, 1.0f));
    } else if (dragTarget_ >= 20 && dragTarget_ <= 24) {
        int idx = dragTarget_ - 20;
        if (idx <= 1) {
            float x0 = (idx == 0) ? 440.0f : 634.0f;
            controller_->uiSetSlotProp(selectedSlot_, idx, 0, std::clamp((lx - x0) / 178.0f, 0.0f, 1.0f));
        } else {
            float x0 = (idx == 2) ? 440.0f : ((idx == 3) ? 568.0f : 696.0f);
            controller_->uiSetSlotProp(selectedSlot_, idx, 0, std::clamp((lx - x0) / 116.0f, 0.0f, 1.0f));
        }
    } else if (dragTarget_ >= 30 && dragTarget_ <= 36) {
        if (dragTarget_ == 30) controller_->uiSetSlotProp(selectedSlot_, 0, 0, std::clamp((lx - 32.0f) / 376.0f, 0.0f, 1.0f));
        else if (dragTarget_ == 31) controller_->uiSetSlotProp(selectedSlot_, 1, 0, std::clamp((lx - 432.0f) / 376.0f, 0.0f, 1.0f));
        else if (dragTarget_ == 32) controller_->uiSetSlotProp(selectedSlot_, 2, 0, std::clamp((lx - 32.0f) / 246.0f, 0.0f, 1.0f));
        else if (dragTarget_ == 33) controller_->uiSetSlotProp(selectedSlot_, 3, 0, std::clamp((lx - 297.0f) / 246.0f, 0.0f, 1.0f));
        else if (dragTarget_ == 36) controller_->uiSetSlotProp(selectedSlot_, 4, 0, std::clamp((lx - 562.0f) / 246.0f, 0.0f, 1.0f));
        else if (dragTarget_ == 34) controller_->uiSetSlotProp(selectedSlot_, 10, 0, std::clamp((lx - 32.0f) / 376.0f, 0.0f, 1.0f));
        else if (dragTarget_ == 35) controller_->uiSetSlotProp(selectedSlot_, 11, 0, std::clamp((lx - 432.0f) / 376.0f, 0.0f, 1.0f));
    } else if (dragTarget_ >= 50 && dragTarget_ <= 53) {
        auto& sl = controller_->slotMirror(selectedSlot_);
        auto& rrs = sl.velLayers[0].rrs;
        if (selectedRR_ >= 0 && selectedRR_ < static_cast<int>(rrs.size())) {
            auto& wi = rrs[static_cast<size_t>(selectedRR_)];
            float wx = 440.0f, ww = 372.0f;
            if (dragTarget_ == 50) wi.startNorm = std::clamp((lx - wx) / ww, 0.0f, wi.endNorm - 0.02f);
            else if (dragTarget_ == 51) wi.endNorm = std::clamp((lx - wx) / ww, wi.startNorm + 0.02f, 1.0f);
            else if (dragTarget_ == 52) {
                float regW = std::max(0.02f, wi.endNorm - wi.startNorm);
                float posN = std::clamp((lx - wx) / ww, wi.startNorm, wi.endNorm);
                wi.fadeInNorm = std::clamp((posN - wi.startNorm) / regW, 0.0f, 0.5f);
            } else if (dragTarget_ == 53) {
                float regW = std::max(0.02f, wi.endNorm - wi.startNorm);
                float posN = std::clamp((lx - wx) / ww, wi.startNorm, wi.endNorm);
                wi.fadeOutNorm = std::clamp((wi.endNorm - posN) / regW, 0.0f, 0.5f);
            }
            controller_->uiUpdateWaveEdit(selectedSlot_, selectedVelLayer_, selectedRR_);
        }
    } else if (dragTarget_ == 60) {
        float nx = std::clamp((lx - 32.0f) / 376.0f, 0.0f, 1.0f) * 2.0f - 1.0f;
        controller_->uiSetStageXY(selectedSlot_, nx, controller_->slotMirror(selectedSlot_).stageY);
    } else if (dragTarget_ == 61) {
        float ny = std::clamp((lx - 432.0f) / 376.0f, 0.0f, 1.0f);
        controller_->uiSetStageXY(selectedSlot_, controller_->slotMirror(selectedSlot_).stageX, ny);
    } else if (dragTarget_ == 70) {
        controller_->uiSetParam(kParamFilterCutoff, std::clamp((lx - 44.0f) / 748.0f, 0.0f, 1.0f));
    } else if (dragTarget_ == 71) {
        controller_->uiSetParam(kParamFilterRes, std::clamp((lx - 44.0f) / 748.0f, 0.0f, 1.0f));
    } else if (dragTarget_ >= 80 && dragTarget_ <= 82) {
        int b = dragTarget_ - 80;
        float gNorm = 1.0f - std::clamp((ly - 244.0f) / 122.0f, 0.0f, 1.0f);
        float xNorm = std::clamp((lx - 44.0f) / 748.0f, 0.0f, 1.0f);
        float fNorm = (b == 0) ? std::clamp((xNorm - 0.06f) / 0.24f, 0.0f, 1.0f)
                    : ((b == 1) ? std::clamp((xNorm - 0.34f) / 0.32f, 0.0f, 1.0f)
                                : std::clamp((xNorm - 0.70f) / 0.24f, 0.0f, 1.0f));
        static const ParamID fIds[3] = { kParamEqLowFreq, kParamEqMidFreq, kParamEqHighFreq };
        static const ParamID gIds[3] = { kParamEqLowGain, kParamEqMidGain, kParamEqHighGain };
        controller_->uiSetParam(fIds[b], fNorm);
        controller_->uiSetParam(gIds[b], gNorm);
    } else if (dragTarget_ >= 83 && dragTarget_ <= 88) {
        int idx = dragTarget_ - 83;
        float x0 = 44.0f + (idx % 3) * 256.0f;
        static const ParamID ids[6] = { kParamEqLowFreq, kParamEqMidFreq, kParamEqHighFreq, kParamEqLowGain, kParamEqMidGain, kParamEqHighGain };
        controller_->uiSetParam(ids[idx], std::clamp((lx - x0) / 236.0f, 0.0f, 1.0f));
    } else if (dragTarget_ >= 90 && dragTarget_ <= 95) {
        int idx = dragTarget_ - 90;
        float x0 = (idx % 2 == 0) ? 44.0f : 436.0f;
        static const ParamID ids[6] = { kParamCompThresh, kParamCompRatio, kParamCompAttack, kParamCompRelease, kParamCompKnee, kParamCompMakeup };
        controller_->uiSetParam(ids[idx], std::clamp((lx - x0) / 356.0f, 0.0f, 1.0f));
    } else if (dragTarget_ >= 100 && dragTarget_ <= 102) {
        static const ParamID ids[3] = { kParamSatDrive, kParamSatWarmth, kParamSatMix };
        controller_->uiSetParam(ids[dragTarget_ - 100], std::clamp((lx - 44.0f) / 748.0f, 0.0f, 1.0f));
    } else if (dragTarget_ >= 110 && dragTarget_ <= 114) {
        int idx = dragTarget_ - 110;
        if (idx == 4) controller_->uiSetParam(kParamDelayMix, std::clamp((lx - 44.0f) / 748.0f, 0.0f, 1.0f));
        else {
            float x0 = (idx % 2 == 0) ? 44.0f : 436.0f;
            static const ParamID ids[4] = { kParamDelayTime, kParamDelayFeedback, kParamDelayTone, kParamDelayWidth };
            controller_->uiSetParam(ids[idx], std::clamp((lx - x0) / 356.0f, 0.0f, 1.0f));
        }
    } else if (dragTarget_ >= 120 && dragTarget_ <= 125) {
        int idx = dragTarget_ - 120;
        float x0 = (idx % 2 == 0) ? 44.0f : 436.0f;
        static const ParamID ids[6] = { kParamRevPreDelay, kParamRevDecay, kParamRevSize, kParamRevLowCut, kParamRevHighCut, kParamRevMix };
        controller_->uiSetParam(ids[idx], std::clamp((lx - x0) / 356.0f, 0.0f, 1.0f));

    } else if (dragTarget_ >= 140 && dragTarget_ <= 148) {
        auto& pf = controller_->slotMirror(selectedSlot_).perf;
        if (dragTarget_ == 140) pf.velCurveMin  = std::clamp(1.0f - (ly - 144.0f) / 112.0f, 0.0f, pf.velCurveMax - 0.08f);
        else if (dragTarget_ == 141) pf.velCurveMax  = std::clamp(1.0f - (ly - 144.0f) / 112.0f, pf.velCurveMin + 0.08f, 1.0f);
        else if (dragTarget_ == 142) pf.velCurveBend = std::clamp((lx - 230.0f) / 312.0f, 0.0f, 1.0f) * 2.0f - 1.0f;
        else if (dragTarget_ == 143) pf.perfRate     = std::clamp((lx - 44.0f) / 492.0f, 0.0f, 1.0f);
        else if (dragTarget_ == 144) pf.perfAmt      = std::clamp((lx - 44.0f) / 492.0f, 0.0f, 1.0f);
        else if (dragTarget_ == 145) pf.randTime     = std::clamp((lx - 584.0f) / 210.0f, 0.0f, 1.0f);
        else if (dragTarget_ == 146) pf.randVel      = std::clamp((lx - 584.0f) / 210.0f, 0.0f, 1.0f);
        else if (dragTarget_ == 147) pf.perfRate     = std::clamp((lx - 238.0f) / 298.0f, 0.0f, 1.0f);
        else if (dragTarget_ == 148) pf.perfAmt      = std::clamp((lx - 224.0f) / 312.0f, 0.0f, 1.0f);
        controller_->uiSetPerfCfg(selectedSlot_);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void WreckageWinView::onMouseUp() {
    dragTarget_ = 0;
    if (activePressedNote_ >= 0) {
        controller_->uiTriggerNote(activePressedNote_, 0.0f, false);
        activePressedNote_ = -1;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

LRESULT CALLBACK WreckageWinView::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WreckageWinView* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<WreckageWinView*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<WreckageWinView*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handleMessage(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT WreckageWinView::handleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            paint();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_COMMAND: {
            if (LOWORD(wParam) == 9001 && HIWORD(wParam) == EN_KILLFOCUS && renameEdit_) {
                commitInlineRename();
                return 0;
            }
            break;
        }
        case WM_DROPFILES: {
            onDropFiles(reinterpret_cast<HDROP>(wParam));
            return 0;
        }
        case WM_TIMER: {
            if (controller_) {
                bool needRepaint = false;
                if (controller_->saveFlashTicks() > 0) {
                    controller_->decSaveFlash();
                    needRepaint = true;
                }
                bool anyPulseNow = false;
                for (int n = 0; n < 128; ++n) {
                    if (controller_->isNotePulsing(n)) { anyPulseNow = true; break; }
                }
                if (anyPulseNow || hadActivePulses_) {
                    controller_->tickNotePulses();
                    hadActivePulses_ = anyPulseNow;
                    needRepaint = true;
                }
                uint32_t fSeq = controller_->waveFocusSeq();
                if (fSeq != lastSeenWaveFocusSeq_) {
                    lastSeenWaveFocusSeq_ = fSeq;
                    if (controller_->waveFocusSlot() == selectedSlot_) {
                        selectedVelLayer_ = std::clamp(controller_->waveFocusVel(), 0, kMaxVelLayers - 1);
                        selectedRR_ = std::clamp(controller_->waveFocusRR(), 0, kMaxRoundRobins - 1);
                    }
                    needRepaint = true;
                }
                uint32_t dSeq = controller_->uiDirtySeq();
                if (dSeq != lastSeenDirtySeq_) {
                    lastSeenDirtySeq_ = dSeq;
                    needRepaint = true;
                }
                uint32_t vSeq = controller_->liveVoiceSeq();
                if (vSeq != lastSeenVoiceSeq_) {
                    lastSeenVoiceSeq_ = vSeq;
                    int lvSlot = controller_->liveVoiceSlot();
                    int lvVel  = controller_->liveVoiceVel();
                    int lvRR   = controller_->liveVoiceRR();
                    if (followMidi_ && lvSlot >= 0 && lvSlot < kTotalSlots) {
                        if (selectedSlot_ != lvSlot) {
                            selectedSlot_ = lvSlot;
                            activeBank_ = lvSlot / 12;
                            controller_->uiSelectSlot(selectedSlot_, std::max(0, lvVel));
                        }
                        if (lvVel >= 0 && lvVel < kMaxVelLayers) selectedVelLayer_ = lvVel;
                        if (lvRR >= 0 && lvRR < kMaxRoundRobins) selectedRR_ = lvRR;
                    } else if (lvSlot == selectedSlot_) {
                        if (lvVel >= 0 && lvVel < kMaxVelLayers) selectedVelLayer_ = lvVel;
                        if (lvRR >= 0 && lvRR < kMaxRoundRobins) selectedRR_ = lvRR;
                    }
                    needRepaint = true;
                } else if (followMidi_) {
                    uint32_t mSeq = controller_->liveMidiNoteSeq();
                    if (mSeq != lastSeenMidiSeq_) {
                        lastSeenMidiSeq_ = mSeq;
                        int mNote = controller_->liveLastMidiNote();
                        for (int s = 0; s < kTotalSlots; ++s) {
                            if (controller_->slotMirror(s).midiNote == mNote) {
                                if (selectedSlot_ != s) {
                                    selectedSlot_ = s;
                                    activeBank_ = s / 12;
                                    controller_->uiSelectSlot(selectedSlot_, selectedVelLayer_);
                                }
                                break;
                            }
                        }
                        needRepaint = true;
                    }
                }
                int vox = controller_->liveVoices();
                float ph = controller_->livePlayheadNorm();
                float ol = controller_->liveOutLevel();
                int lv127 = controller_->liveLastVel127();
                if (vox > 0 || vox != lastDrawnVoices_ || activePressedNote_ >= 0 ||
                    lv127 != lastDrawnVel127_ ||
                    std::fabs(ph - lastDrawnPlayhead_) > 0.002f ||
                    std::fabs(ol - lastDrawnOutLvl_) > 0.004f ||
                    ol > 0.004f) {
                    lastDrawnVoices_ = vox;
                    lastDrawnPlayhead_ = ph;
                    lastDrawnOutLvl_ = ol;
                    lastDrawnVel127_ = lv127;
                    needRepaint = true;
                }
                if (needRepaint) InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            float lx = static_cast<float>(GET_X_LPARAM(lParam)) / std::max(0.1f, uiScale_);
            float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / std::max(0.1f, uiScale_);
            onMouseDoubleClick(lx, ly);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            SetCapture(hwnd);
            float lx = static_cast<float>(GET_X_LPARAM(lParam)) / std::max(0.1f, uiScale_);
            float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / std::max(0.1f, uiScale_);
            onMouseDown(lx, ly);
            return 0;
        }
        case WM_RBUTTONDOWN: {
            float lx = static_cast<float>(GET_X_LPARAM(lParam)) / std::max(0.1f, uiScale_);
            float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / std::max(0.1f, uiScale_);
            onMouseRightDown(lx, ly);
            return 0;
        }
        case WM_MOUSEMOVE: {
            float lx = static_cast<float>(GET_X_LPARAM(lParam)) / std::max(0.1f, uiScale_);
            float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / std::max(0.1f, uiScale_);
            if (dragTarget_ != 0) onMouseMove(lx, ly);
            else if (browserOpen_) onMouseHover(lx, ly);
            return 0;
        }
        case WM_LBUTTONUP: {
            if (GetCapture() == hwnd) ReleaseCapture();
            onMouseUp();
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (browserOpen_) {
                int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ScreenToClient(hwnd, &pt);
                float lx = static_cast<float>(pt.x) / std::max(0.1f, uiScale_);
                int step = (delta > 0) ? -2 : 2;
                if (lx < 502.0f) browserCatScroll_ = std::max(0, browserCatScroll_ + step);
                else browserItemScroll_ = std::max(0, browserItemScroll_ + step);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_SIZE: {
            int w = std::max(200, static_cast<int>(LOWORD(lParam)));
            int h = std::max(200, static_cast<int>(HIWORD(lParam)));
            uiScale_ = static_cast<float>(std::min(w, h)) / static_cast<float>(kBaseUiSize);
            if (rt_) rt_->Resize(D2D1::SizeU(static_cast<UINT32>(w), static_cast<UINT32>(h)));
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace NoiseMu6ix
#endif
