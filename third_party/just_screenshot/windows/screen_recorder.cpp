#include "screen_recorder.h"

#include <audioclient.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <ksmedia.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

#include "gif_writer.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace screenshot {

namespace {

constexpr int kStopButtonId = 1001;
constexpr UINT_PTR kTimerId = 1;
constexpr COLORREF kBorderColorKey = RGB(255, 0, 255);
constexpr int kBorderThickness = 2;
constexpr int kBorderMargin = 3;

void SafeRelease(IUnknown* ptr) {
  if (ptr) {
    ptr->Release();
  }
}

void ExcludeFromCapture(HWND hwnd) {
  if (!hwnd) return;
  SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
}

int64_t QpcNow() {
  LARGE_INTEGER li = {};
  QueryPerformanceCounter(&li);
  return li.QuadPart;
}

int64_t QpcFrequency() {
  LARGE_INTEGER li = {};
  QueryPerformanceFrequency(&li);
  return li.QuadPart > 0 ? li.QuadPart : 1;
}

int64_t Elapsed100ns(int64_t startQpc, int64_t freq) {
  const int64_t delta = QpcNow() - startQpc;
  if (delta <= 0) return 0;
  // Split to avoid int64 overflow over long recordings.
  const int64_t secs = delta / freq;
  const int64_t rem = delta % freq;
  return secs * 10000000LL + (rem * 10000000LL) / freq;
}

struct ScopedTimerResolution {
  explicit ScopedTimerResolution(UINT periodMs) : period_(periodMs) {
    active_ = (timeBeginPeriod(period_) == TIMERR_NOERROR);
  }
  ~ScopedTimerResolution() {
    if (active_) {
      timeEndPeriod(period_);
    }
  }
  UINT period_ = 1;
  bool active_ = false;
};

void WaitUntilQpc(int64_t targetQpc, int64_t freq,
                  const std::atomic<bool>& stopRequested) {
  while (!stopRequested.load()) {
    const int64_t remaining = targetQpc - QpcNow();
    if (remaining <= 0) break;
    const int64_t remainingMs = (remaining * 1000LL) / freq;
    if (remainingMs > 2) {
      Sleep(static_cast<DWORD>(remainingMs - 1));
    } else if (remainingMs >= 1) {
      Sleep(1);
    } else {
      SwitchToThread();
    }
  }
}

void DrawCursorOnDc(HDC hdcMem, int originX, int originY) {
  CURSORINFO cursorInfo = {};
  cursorInfo.cbSize = sizeof(CURSORINFO);
  if (!GetCursorInfo(&cursorInfo) || !(cursorInfo.flags & CURSOR_SHOWING)) {
    return;
  }
  ICONINFO iconInfo = {};
  if (!GetIconInfo(cursorInfo.hCursor, &iconInfo)) {
    return;
  }
  POINT pt = {};
  if (GetCursorPos(&pt)) {
    const int x = pt.x - static_cast<int>(iconInfo.xHotspot) - originX;
    const int y = pt.y - static_cast<int>(iconInfo.yHotspot) - originY;
    DrawIconEx(hdcMem, x, y, cursorInfo.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
  }
  if (iconInfo.hbmMask) DeleteObject(iconInfo.hbmMask);
  if (iconInfo.hbmColor) DeleteObject(iconInfo.hbmColor);
}

bool IsFloatFormat(const WAVEFORMATEX* wf) {
  if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
    return true;
  }
  if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
      wf->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
    return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
  }
  return false;
}

int16_t FloatToInt16(float v) {
  if (v >= 1.0f) return 32767;
  if (v <= -1.0f) return -32768;
  return static_cast<int16_t>(v * 32767.0f);
}

// Converts an arbitrary WASAPI render mix buffer to 16-bit stereo PCM at
// targetSampleRate.
void ConvertWasapiToStereoPcm16(const BYTE* data, UINT32 numFrames, DWORD flags,
                                const WAVEFORMATEX* mixFormat,
                                uint32_t targetSampleRate,
                                std::vector<int16_t>* outSamples) {
  outSamples->clear();
  if (numFrames == 0 || !mixFormat || mixFormat->nSamplesPerSec == 0) return;

  const uint32_t srcRate = mixFormat->nSamplesPerSec;
  const uint32_t srcChannels = mixFormat->nChannels;
  const bool isSilent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data;

  const uint32_t dstFrames =
      srcRate == targetSampleRate
          ? numFrames
          : static_cast<uint32_t>(
                (static_cast<uint64_t>(numFrames) * targetSampleRate) /
                srcRate);
  if (dstFrames == 0) return;

  outSamples->resize(static_cast<size_t>(dstFrames) * 2, 0);
  if (isSilent || srcChannels == 0) {
    return;
  }

  // First convert to stereo float at source rate
  std::vector<float> stereoSrc(static_cast<size_t>(numFrames) * 2, 0.0f);
  const bool isFloat = IsFloatFormat(mixFormat);
  const uint16_t bits = mixFormat->wBitsPerSample;

  for (UINT32 i = 0; i < numFrames; ++i) {
    float left = 0.0f;
    float right = 0.0f;
    if (isFloat && bits == 32) {
      const float* frame =
          reinterpret_cast<const float*>(data) + static_cast<size_t>(i) * srcChannels;
      left = frame[0];
      right = srcChannels >= 2 ? frame[1] : frame[0];
    } else if (!isFloat && bits == 16) {
      const int16_t* frame =
          reinterpret_cast<const int16_t*>(data) + static_cast<size_t>(i) * srcChannels;
      left = static_cast<float>(frame[0]) / 32768.0f;
      right = srcChannels >= 2 ? static_cast<float>(frame[1]) / 32768.0f : left;
    } else if (!isFloat && bits == 32) {
      const int32_t* frame =
          reinterpret_cast<const int32_t*>(data) + static_cast<size_t>(i) * srcChannels;
      left = static_cast<float>(frame[0]) / 2147483648.0f;
      right = srcChannels >= 2 ? static_cast<float>(frame[1]) / 2147483648.0f : left;
    }
    stereoSrc[static_cast<size_t>(i) * 2 + 0] = left;
    stereoSrc[static_cast<size_t>(i) * 2 + 1] = right;
  }

  if (srcRate == targetSampleRate) {
    for (UINT32 i = 0; i < dstFrames; ++i) {
      (*outSamples)[static_cast<size_t>(i) * 2 + 0] =
          FloatToInt16(stereoSrc[static_cast<size_t>(i) * 2 + 0]);
      (*outSamples)[static_cast<size_t>(i) * 2 + 1] =
          FloatToInt16(stereoSrc[static_cast<size_t>(i) * 2 + 1]);
    }
    return;
  }

  // Linear resample to targetSampleRate
  const double step = static_cast<double>(srcRate) / static_cast<double>(targetSampleRate);
  for (uint32_t i = 0; i < dstFrames; ++i) {
    const double pos = i * step;
    const uint32_t idx0 = static_cast<uint32_t>(pos);
    const uint32_t idx1 = (idx0 + 1 < numFrames) ? (idx0 + 1) : (numFrames - 1);
    const float frac = static_cast<float>(pos - idx0);
    const float l = stereoSrc[static_cast<size_t>(idx0) * 2 + 0] * (1.0f - frac) +
                    stereoSrc[static_cast<size_t>(idx1) * 2 + 0] * frac;
    const float r = stereoSrc[static_cast<size_t>(idx0) * 2 + 1] * (1.0f - frac) +
                    stereoSrc[static_cast<size_t>(idx1) * 2 + 1] * frac;
    (*outSamples)[static_cast<size_t>(i) * 2 + 0] = FloatToInt16(l);
    (*outSamples)[static_cast<size_t>(i) * 2 + 1] = FloatToInt16(r);
  }
}

struct WasapiLoopback {
  IMMDeviceEnumerator* enumerator = nullptr;
  IMMDevice* device = nullptr;
  IAudioClient* audioClient = nullptr;
  IAudioCaptureClient* captureClient = nullptr;
  WAVEFORMATEX* mixFormat = nullptr;
  uint32_t targetSampleRate = 48000;
  bool started = false;

  bool Init() {
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                  CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) return false;

    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) return false;

    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                          reinterpret_cast<void**>(&audioClient));
    if (FAILED(hr) || !audioClient) return false;

    hr = audioClient->GetMixFormat(&mixFormat);
    if (FAILED(hr) || !mixFormat) return false;

    targetSampleRate = (mixFormat->nSamplesPerSec == 44100) ? 44100 : 48000;

    // 1 second buffer in 100ns units
    hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_LOOPBACK, 10000000, 0,
                                 mixFormat, nullptr);
    if (FAILED(hr)) return false;

    hr = audioClient->GetService(__uuidof(IAudioCaptureClient),
                                 reinterpret_cast<void**>(&captureClient));
    if (FAILED(hr) || !captureClient) return false;

    return true;
  }

  bool Start() {
    if (!audioClient) return false;
    if (FAILED(audioClient->Start())) return false;
    started = true;
    return true;
  }

  void Cleanup() {
    if (audioClient && started) {
      audioClient->Stop();
      started = false;
    }
    if (mixFormat) {
      CoTaskMemFree(mixFormat);
      mixFormat = nullptr;
    }
    SafeRelease(captureClient);
    captureClient = nullptr;
    SafeRelease(audioClient);
    audioClient = nullptr;
    SafeRelease(device);
    device = nullptr;
    SafeRelease(enumerator);
    enumerator = nullptr;
  }

  ~WasapiLoopback() { Cleanup(); }
};

// Converts top-down 32bpp BGRA (even width & height) to BT.601 studio-range
// NV12 directly so Media Foundation can use hardware H.264 encoding without
// invoking a slow software RGB32->NV12 color converter.
void ConvertBgraToNv12(const uint8_t* bgra, int bgraStride, int width,
                       int height, uint8_t* nv12) {
  uint8_t* yPlane = nv12;
  uint8_t* uvPlane = nv12 + static_cast<size_t>(width) * height;

  for (int y = 0; y < height; y += 2) {
    const uint8_t* row0 = bgra + static_cast<size_t>(y) * bgraStride;
    const uint8_t* row1 = bgra + static_cast<size_t>(y + 1) * bgraStride;
    uint8_t* yOut0 = yPlane + static_cast<size_t>(y) * width;
    uint8_t* yOut1 = yPlane + static_cast<size_t>(y + 1) * width;
    uint8_t* uvOut = uvPlane + static_cast<size_t>(y / 2) * width;

    for (int x = 0; x < width; x += 2) {
      const int idx0 = x * 4;
      const int idx1 = (x + 1) * 4;

      const int b00 = row0[idx0 + 0];
      const int g00 = row0[idx0 + 1];
      const int r00 = row0[idx0 + 2];

      const int b01 = row0[idx1 + 0];
      const int g01 = row0[idx1 + 1];
      const int r01 = row0[idx1 + 2];

      const int b10 = row1[idx0 + 0];
      const int g10 = row1[idx0 + 1];
      const int r10 = row1[idx0 + 2];

      const int b11 = row1[idx1 + 0];
      const int g11 = row1[idx1 + 1];
      const int r11 = row1[idx1 + 2];

      yOut0[x] = static_cast<uint8_t>(
          ((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16);
      yOut0[x + 1] = static_cast<uint8_t>(
          ((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16);
      yOut1[x] = static_cast<uint8_t>(
          ((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16);
      yOut1[x + 1] = static_cast<uint8_t>(
          ((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16);

      const int rAvg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int gAvg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int bAvg = (b00 + b01 + b10 + b11 + 2) >> 2;

      uvOut[x] = static_cast<uint8_t>(
          ((-38 * rAvg - 74 * gAvg + 112 * bAvg + 128) >> 8) + 128);
      uvOut[x + 1] = static_cast<uint8_t>(
          ((112 * rAvg - 94 * gAvg - 18 * bAvg + 128) >> 8) + 128);
    }
  }
}

// Fast GPU desktop capture using DXGI Desktop Duplication (single monitor).
// Falls back cleanly to GDI BitBlt if the capture rect spans monitors or if
// DXGI duplication is unavailable.
struct DxgiDuplicator {
  ID3D11Device* device = nullptr;
  ID3D11DeviceContext* context = nullptr;
  IDXGIOutputDuplication* duplication = nullptr;
  ID3D11Texture2D* staging = nullptr;
  RECT outputRect = {};
  int captureWidth = 0;
  int captureHeight = 0;
  bool hasFrame = false;

  bool Init(const RECT& captureRect) {
    Cleanup();
    captureWidth = captureRect.right - captureRect.left;
    captureHeight = captureRect.bottom - captureRect.top;
    if (captureWidth <= 0 || captureHeight <= 0) return false;

    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                  reinterpret_cast<void**>(&factory))) ||
        !factory) {
      return false;
    }

    IDXGIAdapter1* matchedAdapter = nullptr;
    IDXGIOutput* matchedOutput = nullptr;

    for (UINT a = 0;; ++a) {
      IDXGIAdapter1* adapter = nullptr;
      if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
      for (UINT o = 0;; ++o) {
        IDXGIOutput* output = nullptr;
        if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_OUTPUT_DESC desc = {};
        if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
          const RECT& r = desc.DesktopCoordinates;
          if (captureRect.left >= r.left && captureRect.top >= r.top &&
              captureRect.right <= r.right && captureRect.bottom <= r.bottom) {
            matchedAdapter = adapter;
            matchedOutput = output;
            outputRect = r;
            break;
          }
        }
        output->Release();
      }
      if (matchedOutput) break;
      adapter->Release();
    }
    factory->Release();

    if (!matchedAdapter || !matchedOutput) {
      SafeRelease(matchedOutput);
      SafeRelease(matchedAdapter);
      return false;
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0,
                                        D3D_FEATURE_LEVEL_10_1};
    HRESULT hr = D3D11CreateDevice(
        matchedAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2,
        D3D11_SDK_VERSION, &device, nullptr, &context);
    matchedAdapter->Release();
    if (FAILED(hr) || !device || !context) {
      matchedOutput->Release();
      Cleanup();
      return false;
    }

    IDXGIOutput1* output1 = nullptr;
    hr = matchedOutput->QueryInterface(__uuidof(IDXGIOutput1),
                                       reinterpret_cast<void**>(&output1));
    matchedOutput->Release();
    if (FAILED(hr) || !output1) {
      Cleanup();
      return false;
    }

    hr = output1->DuplicateOutput(device, &duplication);
    output1->Release();
    if (FAILED(hr) || !duplication) {
      Cleanup();
      return false;
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(captureWidth);
    desc.Height = static_cast<UINT>(captureHeight);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    hr = device->CreateTexture2D(&desc, nullptr, &staging);
    if (FAILED(hr) || !staging) {
      Cleanup();
      return false;
    }
    return true;
  }

  // Returns:
  //  1  => new frame copied into outBgra
  //  0  => no desktop change since last frame (caller reuses previous outBgra)
  // -1  => fatal/access lost (caller should fall back to GDI)
  int Capture(const RECT& currentRect, uint8_t* outBgra) {
    if (!duplication || !staging || !context) return -1;
    if (currentRect.left < outputRect.left ||
        currentRect.top < outputRect.top ||
        currentRect.left + captureWidth > outputRect.right ||
        currentRect.top + captureHeight > outputRect.bottom) {
      return -1;
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
    IDXGIResource* desktopRes = nullptr;
    const UINT timeoutMs = hasFrame ? 0 : 100;
    const HRESULT hr =
        duplication->AcquireNextFrame(timeoutMs, &frameInfo, &desktopRes);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
      return hasFrame ? 0 : 0;
    }
    if (FAILED(hr) || !desktopRes) {
      return -1;
    }

    ID3D11Texture2D* desktopTex = nullptr;
    const HRESULT qiHr = desktopRes->QueryInterface(
        __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&desktopTex));
    desktopRes->Release();
    if (FAILED(qiHr) || !desktopTex) {
      duplication->ReleaseFrame();
      return -1;
    }

    D3D11_BOX srcBox = {};
    srcBox.left = static_cast<UINT>(currentRect.left - outputRect.left);
    srcBox.top = static_cast<UINT>(currentRect.top - outputRect.top);
    srcBox.right = srcBox.left + static_cast<UINT>(captureWidth);
    srcBox.bottom = srcBox.top + static_cast<UINT>(captureHeight);
    srcBox.front = 0;
    srcBox.back = 1;

    context->CopySubresourceRegion(staging, 0, 0, 0, 0, desktopTex, 0, &srcBox);
    desktopTex->Release();
    duplication->ReleaseFrame();

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
      return -1;
    }

    const size_t rowBytes = static_cast<size_t>(captureWidth) * 4;
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (int y = 0; y < captureHeight; ++y) {
      std::memcpy(outBgra + static_cast<size_t>(y) * rowBytes,
                  src + static_cast<size_t>(y) * mapped.RowPitch, rowBytes);
    }
    context->Unmap(staging, 0);
    hasFrame = true;
    return 1;
  }

  void Cleanup() {
    SafeRelease(staging);
    staging = nullptr;
    SafeRelease(duplication);
    duplication = nullptr;
    SafeRelease(context);
    context = nullptr;
    SafeRelease(device);
    device = nullptr;
    hasFrame = false;
  }

  ~DxgiDuplicator() { Cleanup(); }
};

}  // namespace

ScreenRecorder::~ScreenRecorder() {
  if (isRecording_.load() || recordThread_.joinable() || uiThread_.joinable()) {
    Stop();
  }
}

bool ScreenRecorder::Start(const RecordingConfig& config,
                           FinishedCallback onFinished,
                           std::string* outError) {
  if (isRecording_.load()) {
    if (outError) *outError = "A recording is already in progress.";
    return false;
  }

  // Join any previous finished threads before starting a new session.
  if (recordThread_.joinable()) recordThread_.join();
  if (uiThread_.joinable()) uiThread_.join();

  config_ = config;
  if (config_.fps < 1) config_.fps = 1;
  if (config_.fps > 60) config_.fps = 60;

  int width = config_.captureRect.right - config_.captureRect.left;
  int height = config_.captureRect.bottom - config_.captureRect.top;
  if (config_.format == RecordingFormat::kMp4) {
    // H.264 requires even dimensions.
    width = (width & ~1);
    height = (height & ~1);
  }
  if (width < 2 || height < 2) {
    if (outError) *outError = "Selected recording region is too small.";
    return false;
  }
  config_.captureRect.right = config_.captureRect.left + width;
  config_.captureRect.bottom = config_.captureRect.top + height;

  onFinished_ = std::move(onFinished);
  stopRequested_.store(false);
  stopTriggeredByUi_.store(false);
  {
    std::lock_guard<std::mutex> lock(resultMutex_);
    lastResult_ = RecordingResult{};
    resultReady_ = false;
  }

  qpcFreq_ = QpcFrequency();
  startQpc_ = QpcNow();
  isRecording_.store(true);

  uiThread_ = std::thread(&ScreenRecorder::RunUiOverlay, this);
  recordThread_ = std::thread(&ScreenRecorder::RunRecording, this);
  return true;
}

RecordingResult ScreenRecorder::Stop() {
  stopRequested_.store(true);
  if (recordThread_.joinable()) {
    recordThread_.join();
  }
  CloseUiOverlay();
  if (uiThread_.joinable()) {
    uiThread_.join();
  }
  isRecording_.store(false);

  std::lock_guard<std::mutex> lock(resultMutex_);
  return lastResult_;
}

void ScreenRecorder::CloseUiOverlay() {
  HWND stopHwnd = nullptr;
  HWND borderHwnd = nullptr;
  {
    std::lock_guard<std::mutex> lock(uiMutex_);
    stopHwnd = stopBarHwnd_;
    borderHwnd = borderHwnd_;
  }
  if (stopHwnd) PostMessage(stopHwnd, WM_CLOSE, 0, 0);
  if (borderHwnd) PostMessage(borderHwnd, WM_CLOSE, 0, 0);
}

// static
LRESULT CALLBACK ScreenRecorder::BorderWndProc(HWND hwnd, UINT msg,
                                               WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc;
      GetClientRect(hwnd, &rc);

      HBRUSH keyBrush = CreateSolidBrush(kBorderColorKey);
      FillRect(hdc, &rc, keyBrush);
      DeleteObject(keyBrush);

      HPEN pen = CreatePen(PS_SOLID, kBorderThickness, RGB(220, 38, 38));
      HPEN oldPen = static_cast<HPEN>(SelectObject(hdc, pen));
      HBRUSH oldBrush =
          static_cast<HBRUSH>(SelectObject(hdc, GetStockObject(NULL_BRUSH)));
      Rectangle(hdc, 1, 1, rc.right - 1, rc.bottom - 1);
      SelectObject(hdc, oldBrush);
      SelectObject(hdc, oldPen);
      DeleteObject(pen);

      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_CLOSE:
      DestroyWindow(hwnd);
      return 0;
  }
  return DefWindowProc(hwnd, msg, wParam, lParam);
}

// static
LRESULT CALLBACK ScreenRecorder::StopBarWndProc(HWND hwnd, UINT msg,
                                                WPARAM wParam, LPARAM lParam) {
  auto* self =
      reinterpret_cast<ScreenRecorder*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
  switch (msg) {
    case WM_NCCREATE: {
      auto* cs = reinterpret_cast<CREATESTRUCT*>(lParam);
      SetWindowLongPtr(hwnd, GWLP_USERDATA,
                       reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
      return TRUE;
    }
    case WM_CREATE: {
      CreateWindowEx(
          0, L"BUTTON", L"Stop",
          WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
          126, 6, 64, 24, hwnd,
          reinterpret_cast<HMENU>(static_cast<INT_PTR>(kStopButtonId)),
          GetModuleHandle(nullptr), nullptr);
      SetTimer(hwnd, kTimerId, 500, nullptr);
      return 0;
    }
    case WM_COMMAND: {
      if (LOWORD(wParam) == kStopButtonId && self) {
        self->stopTriggeredByUi_.store(true);
        self->stopRequested_.store(true);
        return 0;
      }
      break;
    }
    case WM_TIMER: {
      if (wParam == kTimerId) {
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_NCHITTEST: {
      // Allow dragging the bar by its background area
      LRESULT hit = DefWindowProc(hwnd, msg, wParam, lParam);
      return (hit == HTCLIENT) ? HTCAPTION : hit;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc;
      GetClientRect(hwnd, &rc);

      HBRUSH bgBrush = CreateSolidBrush(RGB(28, 28, 32));
      FillRect(hdc, &rc, bgBrush);
      DeleteObject(bgBrush);

      // Red recording indicator dot
      HBRUSH dotBrush = CreateSolidBrush(RGB(239, 68, 68));
      HPEN dotPen = CreatePen(PS_SOLID, 1, RGB(239, 68, 68));
      HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(hdc, dotBrush));
      HPEN oldPen = static_cast<HPEN>(SelectObject(hdc, dotPen));
      Ellipse(hdc, 12, 13, 22, 23);
      SelectObject(hdc, oldBrush);
      SelectObject(hdc, oldPen);
      DeleteObject(dotBrush);
      DeleteObject(dotPen);

      // Elapsed time label
      int64_t elapsedSec = 0;
      if (self) {
        elapsedSec = Elapsed100ns(self->startQpc_, self->qpcFreq_) / 10000000LL;
      }
      wchar_t label[32];
      swprintf_s(label, L"REC %02lld:%02lld", elapsedSec / 60, elapsedSec % 60);

      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, RGB(245, 245, 245));
      HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
      HFONT oldFont = static_cast<HFONT>(SelectObject(hdc, font));
      RECT textRc = {28, 0, 122, rc.bottom};
      DrawText(hdc, label, -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
      SelectObject(hdc, oldFont);

      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_CLOSE:
      KillTimer(hwnd, kTimerId);
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProc(hwnd, msg, wParam, lParam);
}

void ScreenRecorder::RunUiOverlay() {
  HINSTANCE hInst = GetModuleHandle(nullptr);

  const wchar_t* kBorderClass = L"SancRecorderBorderClass";
  WNDCLASSEX borderWc = {};
  borderWc.cbSize = sizeof(WNDCLASSEX);
  borderWc.lpfnWndProc = BorderWndProc;
  borderWc.hInstance = hInst;
  borderWc.lpszClassName = kBorderClass;
  RegisterClassEx(&borderWc);

  const wchar_t* kBarClass = L"SancRecorderStopBarClass";
  WNDCLASSEX barWc = {};
  barWc.cbSize = sizeof(WNDCLASSEX);
  barWc.lpfnWndProc = StopBarWndProc;
  barWc.hInstance = hInst;
  barWc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  barWc.lpszClassName = kBarClass;
  RegisterClassEx(&barWc);

  const int bx = config_.captureRect.left - kBorderMargin;
  const int by = config_.captureRect.top - kBorderMargin;
  const int bw =
      (config_.captureRect.right - config_.captureRect.left) + kBorderMargin * 2;
  const int bh =
      (config_.captureRect.bottom - config_.captureRect.top) + kBorderMargin * 2;

  HWND borderHwnd = CreateWindowEx(
      WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
          WS_EX_NOACTIVATE,
      kBorderClass, L"", WS_POPUP, bx, by, bw, bh, nullptr, nullptr, hInst,
      nullptr);
  if (borderHwnd) {
    SetLayeredWindowAttributes(borderHwnd, kBorderColorKey, 0, LWA_COLORKEY);
    ExcludeFromCapture(borderHwnd);
    ShowWindow(borderHwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(borderHwnd);
  }

  // Position floating Stop bar just below (or above) the capture region.
  constexpr int kBarW = 200;
  constexpr int kBarH = 36;
  const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

  int barX = config_.captureRect.right - kBarW;
  int barY = config_.captureRect.bottom + 8;
  if (barY + kBarH > vy + vh) {
    barY = config_.captureRect.top - kBarH - 8;
  }
  if (barY < vy) {
    barY = vy + 12;
  }
  if (barX < vx + 8) barX = vx + 8;
  if (barX + kBarW > vx + vw - 8) barX = vx + vw - kBarW - 8;

  HWND stopBarHwnd = CreateWindowEx(
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kBarClass,
      L"Recording", WS_POPUP | WS_BORDER, barX, barY, kBarW, kBarH, nullptr,
      nullptr, hInst, this);
  if (stopBarHwnd) {
    ExcludeFromCapture(stopBarHwnd);
    ShowWindow(stopBarHwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(stopBarHwnd);
  }

  {
    std::lock_guard<std::mutex> lock(uiMutex_);
    borderHwnd_ = borderHwnd;
    stopBarHwnd_ = stopBarHwnd;
    uiThreadId_ = GetCurrentThreadId();
  }

  // If stop was already requested before windows were created, close immediately.
  if (stopRequested_.load()) {
    if (stopBarHwnd) PostMessage(stopBarHwnd, WM_CLOSE, 0, 0);
    if (borderHwnd) PostMessage(borderHwnd, WM_CLOSE, 0, 0);
  }

  MSG msg;
  while (GetMessage(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessage(&msg);
  }

  if (borderHwnd && IsWindow(borderHwnd)) {
    DestroyWindow(borderHwnd);
  }

  {
    std::lock_guard<std::mutex> lock(uiMutex_);
    borderHwnd_ = nullptr;
    stopBarHwnd_ = nullptr;
    uiThreadId_ = 0;
  }
}

void ScreenRecorder::RunRecording() {
  RecordingResult result;
  result.outputPath = config_.outputPath;
  result.format = config_.format;
  const int width = config_.captureRect.right - config_.captureRect.left;
  const int height = config_.captureRect.bottom - config_.captureRect.top;
  result.width = width;
  result.height = height;

  const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool comInit = SUCCEEDED(comHr);
  ScopedTimerResolution timerRes(1);

  // Set up reusable top-down 32bpp BGRA DIB section for fast screen capture.
  HDC hdcScreen = GetDC(nullptr);
  HDC hdcMem = hdcScreen ? CreateCompatibleDC(hdcScreen) : nullptr;
  BITMAPINFO bmi = {};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = width;
  bmi.bmiHeader.biHeight = -height;  // Top-down DIB
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  void* dibBits = nullptr;
  HBITMAP hDib = hdcMem ? CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS,
                                           &dibBits, nullptr, 0)
                        : nullptr;
  HBITMAP hOldBmp =
      (hdcMem && hDib) ? static_cast<HBITMAP>(SelectObject(hdcMem, hDib))
                       : nullptr;

  if (!hdcScreen || !hdcMem || !hDib || !dibBits) {
    result.success = false;
    result.errorMessage = "Failed to initialize GDI capture surface.";
  } else if (config_.format == RecordingFormat::kGif) {
    GifWriter gif;
    if (!gif.Open(config_.outputPath, static_cast<uint16_t>(width),
                  static_cast<uint16_t>(height))) {
      result.success = false;
      result.errorMessage = "Failed to open GIF output file.";
    } else {
      const int64_t frameIntervalQpc =
          (std::max)(int64_t{1}, qpcFreq_ / config_.fps);
      const uint16_t delayCs =
          static_cast<uint16_t>((std::max)(1, (100 + config_.fps / 2) / config_.fps));
      int frameCount = 0;
      RECT currentRect = config_.captureRect;
      int64_t nextFrameQpc = QpcNow();

      while (!stopRequested_.load()) {
        if (config_.targetWindow) {
          if (!IsWindow(config_.targetWindow)) {
            stopTriggeredByUi_.store(true);
            stopRequested_.store(true);
            break;
          }
          if (!IsIconic(config_.targetWindow)) {
            RECT winRect = {};
            if (SUCCEEDED(DwmGetWindowAttribute(
                    config_.targetWindow, DWMWA_EXTENDED_FRAME_BOUNDS, &winRect,
                    sizeof(winRect))) ||
                GetWindowRect(config_.targetWindow, &winRect)) {
              currentRect.left = winRect.left;
              currentRect.top = winRect.top;
            }
          }
        }

        if (BitBlt(hdcMem, 0, 0, width, height, hdcScreen, currentRect.left,
                   currentRect.top, SRCCOPY)) {
          if (config_.includeCursor) {
            DrawCursorOnDc(hdcMem, currentRect.left, currentRect.top);
          }
          if (gif.WriteFrame(static_cast<const uint8_t*>(dibBits), width * 4,
                             delayCs)) {
            ++frameCount;
          }
        }

        nextFrameQpc += frameIntervalQpc;
        const int64_t now = QpcNow();
        if (nextFrameQpc < now - frameIntervalQpc * 2) {
          nextFrameQpc = now;
        }
        WaitUntilQpc(nextFrameQpc, qpcFreq_, stopRequested_);
      }

      const bool closedOk = gif.Close();
      result.frameCount = frameCount;
      result.durationMs = Elapsed100ns(startQpc_, qpcFreq_) / 10000LL;
      result.success = closedOk && frameCount > 0;
      if (!result.success && result.errorMessage.empty()) {
        result.errorMessage = "No frames were recorded for GIF.";
      }
    }
  } else {
    // MP4 recording via Windows Media Foundation + optional WASAPI loopback
    const HRESULT mfHr = MFStartup(MF_VERSION);
    if (FAILED(mfHr)) {
      result.success = false;
      result.errorMessage = "Failed to initialize Media Foundation.";
    } else {
      IMFAttributes* sinkAttrs = nullptr;
      IMFSinkWriter* sinkWriter = nullptr;
      IMFMediaType* videoOut = nullptr;
      IMFMediaType* videoIn = nullptr;
      IMFMediaType* audioOut = nullptr;
      IMFMediaType* audioIn = nullptr;
      DWORD videoStreamIndex = 0;
      DWORD audioStreamIndex = 0;
      bool audioEnabled = false;
      WasapiLoopback loopback;

      HRESULT hr = MFCreateAttributes(&sinkAttrs, 2);
      if (SUCCEEDED(hr)) {
        sinkAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        sinkAttrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        hr = MFCreateSinkWriterFromURL(config_.outputPath.c_str(), nullptr,
                                       sinkAttrs, &sinkWriter);
      }

      // Configure H.264 video output stream
      if (SUCCEEDED(hr)) {
        hr = MFCreateMediaType(&videoOut);
      }
      if (SUCCEEDED(hr)) {
        const uint64_t pixelsPerSec =
            static_cast<uint64_t>(width) * height * config_.fps;
        const UINT32 bitrate = static_cast<UINT32>(
            std::clamp<uint64_t>(pixelsPerSec / 3, 4000000ULL, 20000000ULL));
        videoOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        videoOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        videoOut->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        videoOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(videoOut, MF_MT_FRAME_SIZE,
                           static_cast<UINT32>(width),
                           static_cast<UINT32>(height));
        MFSetAttributeRatio(videoOut, MF_MT_FRAME_RATE,
                            static_cast<UINT32>(config_.fps), 1);
        MFSetAttributeRatio(videoOut, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = sinkWriter->AddStream(videoOut, &videoStreamIndex);
      }

      // Configure NV12 video input stream (native hardware H.264 input,
      // avoiding Media Foundation's slow software RGB32->NV12 converter).
      if (SUCCEEDED(hr)) {
        hr = MFCreateMediaType(&videoIn);
      }
      if (SUCCEEDED(hr)) {
        const UINT32 nv12Size =
            static_cast<UINT32>(static_cast<size_t>(width) * height * 3 / 2);
        videoIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        videoIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        videoIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(videoIn, MF_MT_FRAME_SIZE,
                           static_cast<UINT32>(width),
                           static_cast<UINT32>(height));
        MFSetAttributeRatio(videoIn, MF_MT_FRAME_RATE,
                            static_cast<UINT32>(config_.fps), 1);
        MFSetAttributeRatio(videoIn, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        videoIn->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(width));
        videoIn->SetUINT32(MF_MT_SAMPLE_SIZE, nv12Size);
        videoIn->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
        videoIn->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        hr = sinkWriter->SetInputMediaType(videoStreamIndex, videoIn, nullptr);
      }

      // Optionally configure WASAPI loopback + AAC audio stream
      if (SUCCEEDED(hr) && config_.includeAudio && loopback.Init()) {
        const uint32_t sampleRate = loopback.targetSampleRate;
        HRESULT ahr = MFCreateMediaType(&audioOut);
        if (SUCCEEDED(ahr)) {
          audioOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
          audioOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
          audioOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
          audioOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
          audioOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
          audioOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);
          ahr = sinkWriter->AddStream(audioOut, &audioStreamIndex);
        }
        if (SUCCEEDED(ahr)) {
          ahr = MFCreateMediaType(&audioIn);
        }
        if (SUCCEEDED(ahr)) {
          audioIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
          audioIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
          audioIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
          audioIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
          audioIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
          audioIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
          audioIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sampleRate * 4);
          ahr = sinkWriter->SetInputMediaType(audioStreamIndex, audioIn,
                                              nullptr);
        }
        if (SUCCEEDED(ahr)) {
          audioEnabled = true;
        } else {
          loopback.Cleanup();
        }
      }

      if (SUCCEEDED(hr)) {
        hr = sinkWriter->BeginWriting();
      }

      if (FAILED(hr)) {
        result.success = false;
        result.errorMessage = "Failed to start Media Foundation MP4 writer.";
      } else {
        std::mutex writerMutex;
        std::thread audioThread;

        if (audioEnabled && loopback.Start()) {
          audioThread = std::thread([&]() {
            const HRESULT aComHr =
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            std::vector<int16_t> pcm;
            const uint32_t silenceFrames = loopback.targetSampleRate / 50;  // 20ms
            const std::vector<int16_t> silencePcm(
                static_cast<size_t>(silenceFrames) * 2, 0);
            const int64_t silenceDur100ns = 200000LL;  // 20ms in 100ns
            int64_t lastAudioPts = 0;

            auto writeAudioPcm = [&](const int16_t* samples, size_t sampleCount,
                                     int64_t pts, int64_t dur100ns) {
              const DWORD byteLen =
                  static_cast<DWORD>(sampleCount * sizeof(int16_t));
              IMFMediaBuffer* buf = nullptr;
              IMFSample* sample = nullptr;
              if (SUCCEEDED(MFCreateMemoryBuffer(byteLen, &buf))) {
                BYTE* dst = nullptr;
                if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr))) {
                  std::memcpy(dst, samples, byteLen);
                  buf->Unlock();
                  buf->SetCurrentLength(byteLen);
                  if (SUCCEEDED(MFCreateSample(&sample))) {
                    sample->AddBuffer(buf);
                    sample->SetSampleTime(pts);
                    sample->SetSampleDuration(dur100ns);
                    std::lock_guard<std::mutex> lock(writerMutex);
                    sinkWriter->WriteSample(audioStreamIndex, sample);
                    SafeRelease(sample);
                  }
                }
                SafeRelease(buf);
              }
            };

            while (!stopRequested_.load()) {
              UINT32 packetFrames = 0;
              if (FAILED(loopback.captureClient->GetNextPacketSize(
                      &packetFrames))) {
                break;
              }
              if (packetFrames == 0) {
                // Keep the MP4 audio stream advancing during system silence so
                // IMFSinkWriter never stalls interleaving video frames.
                const int64_t now100ns = Elapsed100ns(startQpc_, qpcFreq_);
                while (now100ns - lastAudioPts >= silenceDur100ns &&
                       !stopRequested_.load()) {
                  writeAudioPcm(silencePcm.data(), silencePcm.size(),
                                lastAudioPts, silenceDur100ns);
                  lastAudioPts += silenceDur100ns;
                }
                Sleep(10);
                continue;
              }

              while (packetFrames > 0 && !stopRequested_.load()) {
                BYTE* data = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;
                if (FAILED(loopback.captureClient->GetBuffer(
                        &data, &numFrames, &flags, nullptr, nullptr))) {
                  break;
                }

                ConvertWasapiToStereoPcm16(data, numFrames, flags,
                                           loopback.mixFormat,
                                           loopback.targetSampleRate, &pcm);
                loopback.captureClient->ReleaseBuffer(numFrames);

                if (!pcm.empty()) {
                  const uint64_t dstFrames = pcm.size() / 2;
                  const int64_t dur100ns = static_cast<int64_t>(
                      (dstFrames * 10000000ULL) / loopback.targetSampleRate);
                  int64_t pts = Elapsed100ns(startQpc_, qpcFreq_) - dur100ns;
                  if (pts < lastAudioPts) pts = lastAudioPts;
                  writeAudioPcm(pcm.data(), pcm.size(), pts, dur100ns);
                  lastAudioPts = pts + dur100ns;
                }

                if (FAILED(loopback.captureClient->GetNextPacketSize(
                        &packetFrames))) {
                  packetFrames = 0;
                }
              }
            }

            if (SUCCEEDED(aComHr)) CoUninitialize();
          });
        }

        const int64_t frameDur100ns = 10000000LL / config_.fps;
        const int64_t frameIntervalQpc =
            (std::max)(int64_t{1}, qpcFreq_ / config_.fps);
        const DWORD nv12Bytes =
            static_cast<DWORD>(static_cast<size_t>(width) * height * 3 / 2);

        // Decouple high-precision capture from H.264 encoding via a bounded
        // NV12 buffer pool so capture maintains steady frame pacing.
        struct QueuedFrame {
          std::vector<uint8_t> data;
          int64_t pts = 0;
        };
        constexpr size_t kMaxQueueDepth = 8;
        std::mutex queueMutex;
        std::condition_variable queueCv;
        std::deque<QueuedFrame> pendingFrames;
        std::vector<std::vector<uint8_t>> freeBuffers;
        bool captureDone = false;
        std::atomic<int> encodedFrameCount{0};

        std::thread videoEncodeThread([&]() {
          const HRESULT vComHr =
              CoInitializeEx(nullptr, COINIT_MULTITHREADED);

          auto emitVideoSample = [&](QueuedFrame& frame, int64_t dur100ns) {
            IMFMediaBuffer* buffer = nullptr;
            IMFSample* sample = nullptr;
            if (SUCCEEDED(MFCreateMemoryBuffer(nv12Bytes, &buffer))) {
              BYTE* dst = nullptr;
              if (SUCCEEDED(buffer->Lock(&dst, nullptr, nullptr))) {
                std::memcpy(dst, frame.data.data(), nv12Bytes);
                buffer->Unlock();
                buffer->SetCurrentLength(nv12Bytes);
                if (SUCCEEDED(MFCreateSample(&sample))) {
                  sample->AddBuffer(buffer);
                  sample->SetSampleTime(frame.pts);
                  sample->SetSampleDuration(dur100ns);
                  {
                    std::lock_guard<std::mutex> lock(writerMutex);
                    if (SUCCEEDED(sinkWriter->WriteSample(videoStreamIndex,
                                                          sample))) {
                      encodedFrameCount.fetch_add(1);
                    }
                  }
                  SafeRelease(sample);
                }
              }
              SafeRelease(buffer);
            }
            std::lock_guard<std::mutex> lock(queueMutex);
            if (freeBuffers.size() < kMaxQueueDepth) {
              freeBuffers.push_back(std::move(frame.data));
            }
          };

          bool hasHeld = false;
          QueuedFrame held;

          while (true) {
            QueuedFrame next;
            {
              std::unique_lock<std::mutex> lock(queueMutex);
              queueCv.wait(lock, [&]() {
                return !pendingFrames.empty() || captureDone;
              });
              if (pendingFrames.empty() && captureDone) {
                break;
              }
              next = std::move(pendingFrames.front());
              pendingFrames.pop_front();
            }

            if (hasHeld) {
              const int64_t dur =
                  (std::max)(int64_t{1}, next.pts - held.pts);
              emitVideoSample(held, dur);
            }
            held = std::move(next);
            hasHeld = true;
          }

          if (hasHeld) {
            emitVideoSample(held, frameDur100ns);
          }

          if (SUCCEEDED(vComHr)) CoUninitialize();
        });

        // Prefer fast DXGI Desktop Duplication; fall back to GDI BitBlt if
        // unavailable (e.g. multi-monitor spanning or RDP).
        DxgiDuplicator dxgi;
        bool useDxgi = dxgi.Init(config_.captureRect);
        std::vector<uint8_t> cleanBgra;
        if (useDxgi) {
          cleanBgra.resize(static_cast<size_t>(width) * height * 4, 0);
        }

        int64_t lastVideoPts = -1;
        RECT currentRect = config_.captureRect;
        int64_t nextFrameQpc = QpcNow();

        while (!stopRequested_.load()) {
          if (config_.targetWindow) {
            if (!IsWindow(config_.targetWindow)) {
              stopTriggeredByUi_.store(true);
              stopRequested_.store(true);
              break;
            }
            if (!IsIconic(config_.targetWindow)) {
              RECT winRect = {};
              if (SUCCEEDED(DwmGetWindowAttribute(
                      config_.targetWindow, DWMWA_EXTENDED_FRAME_BOUNDS,
                      &winRect, sizeof(winRect))) ||
                  GetWindowRect(config_.targetWindow, &winRect)) {
                currentRect.left = winRect.left;
                currentRect.top = winRect.top;
              }
            }
          }

          bool captured = false;
          if (useDxgi) {
            const int status = dxgi.Capture(currentRect, cleanBgra.data());
            if (status >= 0 && dxgi.hasFrame) {
              std::memcpy(dibBits, cleanBgra.data(), cleanBgra.size());
              captured = true;
            } else if (status < 0) {
              dxgi.Cleanup();
              useDxgi = false;
            }
          }

          if (!captured) {
            captured = BitBlt(hdcMem, 0, 0, width, height, hdcScreen,
                              currentRect.left, currentRect.top, SRCCOPY) != 0;
          }

          if (captured) {
            if (config_.includeCursor) {
              DrawCursorOnDc(hdcMem, currentRect.left, currentRect.top);
            }

            int64_t pts = Elapsed100ns(startQpc_, qpcFreq_);
            if (pts <= lastVideoPts) {
              pts = lastVideoPts + 1;
            }
            lastVideoPts = pts;

            std::vector<uint8_t> buf;
            bool shouldQueue = false;
            {
              std::lock_guard<std::mutex> lock(queueMutex);
              if (pendingFrames.size() < kMaxQueueDepth) {
                if (!freeBuffers.empty()) {
                  buf = std::move(freeBuffers.back());
                  freeBuffers.pop_back();
                } else {
                  buf.resize(nv12Bytes);
                }
                shouldQueue = true;
              }
            }
            if (shouldQueue) {
              ConvertBgraToNv12(static_cast<const uint8_t*>(dibBits), width * 4,
                                width, height, buf.data());
              {
                std::lock_guard<std::mutex> lock(queueMutex);
                pendingFrames.push_back(QueuedFrame{std::move(buf), pts});
              }
              queueCv.notify_one();
            }
          }

          nextFrameQpc += frameIntervalQpc;
          const int64_t now = QpcNow();
          if (nextFrameQpc < now - frameIntervalQpc * 2) {
            nextFrameQpc = now;
          }
          WaitUntilQpc(nextFrameQpc, qpcFreq_, stopRequested_);
        }

        dxgi.Cleanup();

        {
          std::lock_guard<std::mutex> lock(queueMutex);
          captureDone = true;
        }
        queueCv.notify_all();
        if (videoEncodeThread.joinable()) {
          videoEncodeThread.join();
        }

        if (audioThread.joinable()) {
          audioThread.join();
        }
        loopback.Cleanup();

        const int frameCount = encodedFrameCount.load();
        const HRESULT finalizeHr = sinkWriter->Finalize();
        result.frameCount = frameCount;
        result.durationMs = Elapsed100ns(startQpc_, qpcFreq_) / 10000LL;
        result.success = SUCCEEDED(finalizeHr) && frameCount > 0;
        if (!result.success && result.errorMessage.empty()) {
          result.errorMessage = "Failed to finalize MP4 file.";
        }
      }

      SafeRelease(audioIn);
      SafeRelease(audioOut);
      SafeRelease(videoIn);
      SafeRelease(videoOut);
      SafeRelease(sinkWriter);
      SafeRelease(sinkAttrs);
      MFShutdown();
    }
  }

  if (hdcMem && hOldBmp) SelectObject(hdcMem, hOldBmp);
  if (hDib) DeleteObject(hDib);
  if (hdcMem) DeleteDC(hdcMem);
  if (hdcScreen) ReleaseDC(nullptr, hdcScreen);
  if (comInit) CoUninitialize();

  CloseUiOverlay();
  {
    std::lock_guard<std::mutex> lock(resultMutex_);
    lastResult_ = result;
    resultReady_ = true;
  }
  isRecording_.store(false);

  if (stopTriggeredByUi_.load() && onFinished_) {
    onFinished_(result);
  }
}

}  // namespace screenshot
