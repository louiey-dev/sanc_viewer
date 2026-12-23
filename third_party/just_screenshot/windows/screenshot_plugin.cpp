#include "screenshot_plugin.h"

// This must be included before many other Windows headers.
#include <windows.h>
#include <wingdi.h>
#include <wincodec.h>
#include <windowsx.h>  // For GET_X_LPARAM and GET_Y_LPARAM
#include <dwmapi.h>

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>
#include <flutter/standard_method_codec.h>

#include <memory>
#include <sstream>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "dwmapi.lib")

namespace screenshot {

// Helper function to encode HBITMAP to PNG bytes using WIC
std::vector<uint8_t> EncodeBitmapToPNG(HBITMAP hBitmap, int width, int height) {
  std::vector<uint8_t> pngBytes;
  
  // Initialize COM
  HRESULT hr = CoInitialize(nullptr);
  bool comInitialized = SUCCEEDED(hr);
  
  IWICImagingFactory* pFactory = nullptr;
  IWICBitmap* pWICBitmap = nullptr;
  IWICStream* pStream = nullptr;
  IWICBitmapEncoder* pEncoder = nullptr;
  IWICBitmapFrameEncode* pFrameEncode = nullptr;
  
  do {
    // Create WIC factory
    hr = CoCreateInstance(
      CLSID_WICImagingFactory,
      nullptr,
      CLSCTX_INPROC_SERVER,
      IID_IWICImagingFactory,
      reinterpret_cast<LPVOID*>(&pFactory)
    );
    if (FAILED(hr)) break;
    
    // Create WIC bitmap from HBITMAP
    hr = pFactory->CreateBitmapFromHBITMAP(hBitmap, nullptr, WICBitmapUseAlpha, &pWICBitmap);
    if (FAILED(hr)) break;
    
    // Create WIC stream
    hr = pFactory->CreateStream(&pStream);
    if (FAILED(hr)) break;
    
    // Create memory stream using IStream
    IStream* pMemStream = nullptr;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &pMemStream);
    if (FAILED(hr)) break;
    
    // Initialize WIC stream from IStream
    hr = pStream->InitializeFromIStream(pMemStream);
    pMemStream->Release();
    if (FAILED(hr)) break;
    
    // Create PNG encoder
    hr = pFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &pEncoder);
    if (FAILED(hr)) break;
    
    hr = pEncoder->Initialize(pStream, WICBitmapEncoderNoCache);
    if (FAILED(hr)) break;
    
    // Create frame
    hr = pEncoder->CreateNewFrame(&pFrameEncode, nullptr);
    if (FAILED(hr)) break;
    
    hr = pFrameEncode->Initialize(nullptr);
    if (FAILED(hr)) break;
    
    hr = pFrameEncode->SetSize(width, height);
    if (FAILED(hr)) break;
    
    WICPixelFormatGUID formatGUID = GUID_WICPixelFormat32bppBGRA;
    hr = pFrameEncode->SetPixelFormat(&formatGUID);
    if (FAILED(hr)) break;
    
    hr = pFrameEncode->WriteSource(pWICBitmap, nullptr);
    if (FAILED(hr)) break;
    
    hr = pFrameEncode->Commit();
    if (FAILED(hr)) break;
    
    hr = pEncoder->Commit();
    if (FAILED(hr)) break;
    
    // Get data from stream
    ULARGE_INTEGER streamSize;
    IStream* pIStream = nullptr;
    hr = pStream->QueryInterface(IID_IStream, reinterpret_cast<void**>(&pIStream));
    if (SUCCEEDED(hr)) {
      STATSTG stat;
      if (SUCCEEDED(pIStream->Stat(&stat, STATFLAG_NONAME))) {
        streamSize = stat.cbSize;
        pngBytes.resize(static_cast<size_t>(streamSize.QuadPart));
        
        LARGE_INTEGER zero = {};
        pIStream->Seek(zero, STREAM_SEEK_SET, nullptr);
        
        ULONG bytesRead = 0;
        pIStream->Read(pngBytes.data(), static_cast<ULONG>(pngBytes.size()), &bytesRead);
      }
      pIStream->Release();
    }
    
  } while (false);
  
  // Cleanup
  if (pFrameEncode) pFrameEncode->Release();
  if (pEncoder) pEncoder->Release();
  if (pStream) pStream->Release();
  if (pWICBitmap) pWICBitmap->Release();
  if (pFactory) pFactory->Release();
  
  if (comInitialized) {
    CoUninitialize();
  }
  
  return pngBytes;
}

// Capture screen to HBITMAP
HBITMAP CaptureScreenToBitmap(int* width, int* height, bool includeCursor) {
  // Set DPI awareness
  SetProcessDPIAware();
  
  // Get screen DC
  HDC hdcScreen = GetDC(nullptr);
  if (!hdcScreen) return nullptr;
  
  // The virtual desktop includes every monitor, including negative origins.
  const int originX = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int originY = GetSystemMetrics(SM_YVIRTUALSCREEN);
  *width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  *height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  
  // Create compatible DC
  HDC hdcMemory = CreateCompatibleDC(hdcScreen);
  if (!hdcMemory) {
    ReleaseDC(nullptr, hdcScreen);
    return nullptr;
  }
  
  // Create compatible bitmap
  HBITMAP hBitmap = CreateCompatibleBitmap(hdcScreen, *width, *height);
  if (!hBitmap) {
    DeleteDC(hdcMemory);
    ReleaseDC(nullptr, hdcScreen);
    return nullptr;
  }
  
  // Select bitmap into memory DC
  HBITMAP hOldBitmap = static_cast<HBITMAP>(SelectObject(hdcMemory, hBitmap));
  
  // Copy screen to bitmap
  if (!BitBlt(hdcMemory, 0, 0, *width, *height, hdcScreen,
              originX, originY, SRCCOPY | CAPTUREBLT)) {
    SelectObject(hdcMemory, hOldBitmap);
    DeleteObject(hBitmap);
    DeleteDC(hdcMemory);
    ReleaseDC(nullptr, hdcScreen);
    return nullptr;
  }
  
  // Draw cursor if requested
  if (includeCursor) {
    CURSORINFO cursorInfo = {};
    cursorInfo.cbSize = sizeof(CURSORINFO);
    
    if (GetCursorInfo(&cursorInfo) && (cursorInfo.flags & CURSOR_SHOWING)) {
      ICONINFO iconInfo;
      if (GetIconInfo(cursorInfo.hCursor, &iconInfo)) {
        POINT pt;
        GetCursorPos(&pt);
        int x = pt.x - iconInfo.xHotspot - originX;
        int y = pt.y - iconInfo.yHotspot - originY;
        
        DrawIconEx(hdcMemory, x, y, cursorInfo.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
        
        if (iconInfo.hbmMask) DeleteObject(iconInfo.hbmMask);
        if (iconInfo.hbmColor) DeleteObject(iconInfo.hbmColor);
      }
    }
  }
  
  // Restore old bitmap and cleanup DCs
  SelectObject(hdcMemory, hOldBitmap);
  DeleteDC(hdcMemory);
  ReleaseDC(nullptr, hdcScreen);
  
  return hBitmap;
}

// Structure to hold selection state
struct SelectionState {
  POINT startPoint;
  POINT currentPoint;
  POINT cursorPoint;
  bool hasCursorPoint;
  bool isSelecting;
  bool cancelled;
  RECT selectedRect;
  POINT selectedWindowPoint;
  bool selectWindow;
};

// Global state for overlay window (will be set during overlay creation)
static SelectionState* g_selectionState = nullptr;

// Window procedure for overlay window
LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  if (!g_selectionState) return DefWindowProc(hwnd, msg, wParam, lParam);
  
  switch (msg) {
    case WM_LBUTTONDOWN: {
      if (g_selectionState->selectWindow) {
        SetCapture(hwnd);
        return 0;
      }
      // Capture start point
      g_selectionState->startPoint.x = GET_X_LPARAM(lParam);
      g_selectionState->startPoint.y = GET_Y_LPARAM(lParam);
      g_selectionState->currentPoint = g_selectionState->startPoint;
      g_selectionState->cursorPoint = g_selectionState->startPoint;
      g_selectionState->hasCursorPoint = true;
      g_selectionState->isSelecting = true;
      SetCapture(hwnd);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    
    case WM_MOUSEMOVE: {
      if (!g_selectionState->selectWindow) {
        g_selectionState->cursorPoint.x = GET_X_LPARAM(lParam);
        g_selectionState->cursorPoint.y = GET_Y_LPARAM(lParam);
        g_selectionState->hasCursorPoint = true;
        if (g_selectionState->isSelecting) {
          g_selectionState->currentPoint = g_selectionState->cursorPoint;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    
    case WM_LBUTTONUP: {
      if (g_selectionState->selectWindow) {
        POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ClientToScreen(hwnd, &point);
        g_selectionState->selectedWindowPoint = point;
        ReleaseCapture();
        DestroyWindow(hwnd);
        return 0;
      }
      if (g_selectionState->isSelecting) {
        // Capture end point
        g_selectionState->currentPoint.x = GET_X_LPARAM(lParam);
        g_selectionState->currentPoint.y = GET_Y_LPARAM(lParam);
        g_selectionState->isSelecting = false;
        ReleaseCapture();
        
        // Normalize rectangle (handle reverse selection)
        int left = min(g_selectionState->startPoint.x, g_selectionState->currentPoint.x);
        int top = min(g_selectionState->startPoint.y, g_selectionState->currentPoint.y);
        int right = max(g_selectionState->startPoint.x, g_selectionState->currentPoint.x);
        int bottom = max(g_selectionState->startPoint.y, g_selectionState->currentPoint.y);
        
        g_selectionState->selectedRect.left = left;
        g_selectionState->selectedRect.top = top;
        g_selectionState->selectedRect.right = right;
        g_selectionState->selectedRect.bottom = bottom;
        
        // Close overlay
        DestroyWindow(hwnd);
      }
      return 0;
    }
    
    case WM_KEYDOWN: {
      if (wParam == VK_ESCAPE) {
        // User cancelled
        g_selectionState->cancelled = true;
        DestroyWindow(hwnd);
      }
      return 0;
    }
    
    case WM_RBUTTONDOWN: {
      // Right-click cancels
      g_selectionState->cancelled = true;
      DestroyWindow(hwnd);
      return 0;
    }
    
    case WM_ERASEBKGND:
      // Prevent default erase to avoid flicker
      return 1;
    
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      
      // Get client area
      RECT clientRect;
      GetClientRect(hwnd, &clientRect);
      int width = clientRect.right - clientRect.left;
      int height = clientRect.bottom - clientRect.top;
      
      // Create double buffer
      HDC hdcMem = CreateCompatibleDC(hdc);
      HBITMAP hbmMem = CreateCompatibleBitmap(hdc, width, height);
      HBITMAP hbmOld = static_cast<HBITMAP>(SelectObject(hdcMem, hbmMem));
      
      // Fill background with semi-transparent black
      HBRUSH hBrush = CreateSolidBrush(RGB(0, 0, 0));
      FillRect(hdcMem, &clientRect, hBrush);
      DeleteObject(hBrush);
      
      const bool hasSelection =
          !g_selectionState->selectWindow &&
          (g_selectionState->isSelecting ||
           (g_selectionState->selectedRect.right >
            g_selectionState->selectedRect.left));

      // Draw full-screen vertical and horizontal guide lines in region mode
      if (!g_selectionState->selectWindow) {
        HPEN hGuidePen = CreatePen(PS_DASH, 1, RGB(0, 200, 255));
        HPEN hOldGuidePen =
            static_cast<HPEN>(SelectObject(hdcMem, hGuidePen));
        int oldBkMode = SetBkMode(hdcMem, TRANSPARENT);

        auto drawVerticalLine = [&](int lineX) {
          MoveToEx(hdcMem, lineX, 0, nullptr);
          LineTo(hdcMem, lineX, height);
        };
        auto drawHorizontalLine = [&](int lineY) {
          MoveToEx(hdcMem, 0, lineY, nullptr);
          LineTo(hdcMem, width, lineY);
        };

        if (hasSelection) {
          int left = min(g_selectionState->startPoint.x,
                         g_selectionState->currentPoint.x);
          int top = min(g_selectionState->startPoint.y,
                        g_selectionState->currentPoint.y);
          int right = max(g_selectionState->startPoint.x,
                          g_selectionState->currentPoint.x);
          int bottom = max(g_selectionState->startPoint.y,
                           g_selectionState->currentPoint.y);

          drawVerticalLine(left);
          if (right != left) {
            drawVerticalLine(right);
          }
          drawHorizontalLine(top);
          if (bottom != top) {
            drawHorizontalLine(bottom);
          }
        } else if (g_selectionState->hasCursorPoint) {
          drawVerticalLine(g_selectionState->cursorPoint.x);
          drawHorizontalLine(g_selectionState->cursorPoint.y);
        }

        SetBkMode(hdcMem, oldBkMode);
        SelectObject(hdcMem, hOldGuidePen);
        DeleteObject(hGuidePen);
      }

      // Draw selection rectangle if selecting
      if (hasSelection) {
        int left = min(g_selectionState->startPoint.x, g_selectionState->currentPoint.x);
        int top = min(g_selectionState->startPoint.y, g_selectionState->currentPoint.y);
        int right = max(g_selectionState->startPoint.x, g_selectionState->currentPoint.x);
        int bottom = max(g_selectionState->startPoint.y, g_selectionState->currentPoint.y);
        
        if (right > left && bottom > top) {
          RECT selRect = {left, top, right, bottom};
          
          // Clear selection area (make it visible)
          HBRUSH hClearBrush = CreateSolidBrush(RGB(255, 255, 255));
          FillRect(hdcMem, &selRect, hClearBrush);
          DeleteObject(hClearBrush);
          
          // Draw border around selection
          HPEN hPen = CreatePen(PS_SOLID, 2, RGB(0, 120, 215)); // Blue border
          HPEN hOldPen = static_cast<HPEN>(SelectObject(hdcMem, hPen));
          HBRUSH hOldBrush = static_cast<HBRUSH>(
              SelectObject(hdcMem, GetStockObject(NULL_BRUSH)));
          Rectangle(hdcMem, left, top, right, bottom);
          SelectObject(hdcMem, hOldBrush);
          SelectObject(hdcMem, hOldPen);
          DeleteObject(hPen);
        }
      }
      
      // Copy buffer to screen
      BitBlt(hdc, 0, 0, width, height, hdcMem, 0, 0, SRCCOPY);
      
      // Cleanup
      SelectObject(hdcMem, hbmOld);
      DeleteObject(hbmMem);
      DeleteDC(hdcMem);
      
      EndPaint(hwnd, &ps);
      return 0;
    }
    
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  
  return DefWindowProc(hwnd, msg, wParam, lParam);
}

constexpr UINT kMsgRecordingFinished = WM_APP + 1;

std::wstring Utf8ToWide(const std::string& utf8) {
  if (utf8.empty()) return std::wstring();
  const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                                      static_cast<int>(utf8.size()), nullptr, 0);
  if (len <= 0) return std::wstring();
  std::wstring wide(static_cast<size_t>(len), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()),
                      wide.data(), len);
  return wide;
}

std::string WideToUtf8(const std::wstring& wide) {
  if (wide.empty()) return std::string();
  const int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                                      static_cast<int>(wide.size()), nullptr, 0,
                                      nullptr, nullptr);
  if (len <= 0) return std::string();
  std::string utf8(static_cast<size_t>(len), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
                      utf8.data(), len, nullptr, nullptr);
  return utf8;
}

flutter::EncodableMap RecordingResultToMap(const RecordingResult& res) {
  flutter::EncodableMap map;
  map[flutter::EncodableValue("success")] = flutter::EncodableValue(res.success);
  map[flutter::EncodableValue("outputPath")] =
      flutter::EncodableValue(WideToUtf8(res.outputPath));
  map[flutter::EncodableValue("width")] = flutter::EncodableValue(res.width);
  map[flutter::EncodableValue("height")] = flutter::EncodableValue(res.height);
  map[flutter::EncodableValue("durationMs")] =
      flutter::EncodableValue(static_cast<int64_t>(res.durationMs));
  map[flutter::EncodableValue("frameCount")] =
      flutter::EncodableValue(res.frameCount);
  map[flutter::EncodableValue("format")] = flutter::EncodableValue(
      res.format == RecordingFormat::kGif ? "gif" : "mp4");
  if (!res.errorMessage.empty()) {
    map[flutter::EncodableValue("error")] =
        flutter::EncodableValue(res.errorMessage);
  }
  return map;
}

// Interactive overlay to select a screen region or visible window.
bool SelectCaptureTarget(bool selectWindow, RECT* outRect, HWND* outWindow,
                         bool* cancelled) {
  *cancelled = false;
  if (outWindow) *outWindow = nullptr;

  // Set DPI awareness
  SetProcessDPIAware();

  // An overlay at (0, 0) only covers the primary monitor.
  const int virtualX = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int virtualY = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int screenWidth = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  const int screenHeight = GetSystemMetrics(SM_CYVIRTUALSCREEN);

  // Initialize selection state
  SelectionState state = {};
  state.isSelecting = false;
  state.cancelled = false;
  state.selectWindow = selectWindow;
  g_selectionState = &state;

  // Register window class
  const wchar_t* className = L"ScreenshotOverlayClass";
  WNDCLASSEX wc = {};
  wc.cbSize = sizeof(WNDCLASSEX);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = OverlayWndProc;
  wc.hInstance = GetModuleHandle(nullptr);
  wc.hCursor = LoadCursor(nullptr, IDC_CROSS);
  wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
  wc.lpszClassName = className;

  if (!RegisterClassEx(&wc)) {
    // Class might already be registered
    if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      g_selectionState = nullptr;
      return false;
    }
  }

  // Create fullscreen layered window
  HWND hwndOverlay = CreateWindowEx(
      WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, className,
      L"Screenshot Overlay", WS_POPUP, virtualX, virtualY, screenWidth,
      screenHeight, nullptr, nullptr, GetModuleHandle(nullptr), nullptr);

  if (!hwndOverlay) {
    UnregisterClass(className, GetModuleHandle(nullptr));
    g_selectionState = nullptr;
    return false;
  }

  // Initialize cursor position so crosshair guide lines appear immediately
  if (!selectWindow) {
    POINT initialCursor = {};
    if (GetCursorPos(&initialCursor) &&
        ScreenToClient(hwndOverlay, &initialCursor)) {
      state.cursorPoint = initialCursor;
      state.hasCursorPoint = true;
    }
  }

  // Set semi-transparent background (50% opacity)
  SetLayeredWindowAttributes(hwndOverlay, 0, 128, LWA_ALPHA);

  // Show overlay
  ShowWindow(hwndOverlay, SW_SHOW);
  UpdateWindow(hwndOverlay);
  SetForegroundWindow(hwndOverlay);

  // Message loop
  MSG msg;
  while (GetMessage(&msg, nullptr, 0, 0)) {
    TranslateMessage(&msg);
    DispatchMessage(&msg);
  }

  // Cleanup window
  UnregisterClass(className, GetModuleHandle(nullptr));
  // Wait for the compositor to remove the overlay before reading screen pixels.
  DwmFlush();

  // Check if cancelled
  if (state.cancelled) {
    *cancelled = true;
    g_selectionState = nullptr;
    return false;
  }

  RECT captureRect = state.selectedRect;
  HWND targetWindow = nullptr;
  if (selectWindow) {
    targetWindow = WindowFromPoint(state.selectedWindowPoint);
    targetWindow = targetWindow ? GetAncestor(targetWindow, GA_ROOT) : nullptr;
    if (!targetWindow || targetWindow == GetDesktopWindow() ||
        targetWindow == GetShellWindow()) {
      *cancelled = true;
      g_selectionState = nullptr;
      return false;
    }
    if (FAILED(DwmGetWindowAttribute(targetWindow, DWMWA_EXTENDED_FRAME_BOUNDS,
                                     &captureRect, sizeof(captureRect)))) {
      if (!GetWindowRect(targetWindow, &captureRect)) {
        g_selectionState = nullptr;
        return false;
      }
    }
  } else {
    OffsetRect(&captureRect, virtualX, virtualY);
  }

  // The selected window can extend beyond a monitor edge.
  captureRect.left = max(captureRect.left, virtualX);
  captureRect.top = max(captureRect.top, virtualY);
  captureRect.right = min(captureRect.right, virtualX + screenWidth);
  captureRect.bottom = min(captureRect.bottom, virtualY + screenHeight);
  const int selWidth = captureRect.right - captureRect.left;
  const int selHeight = captureRect.bottom - captureRect.top;

  g_selectionState = nullptr;
  if (selWidth <= 0 || selHeight <= 0) {
    *cancelled = true;
    return false;
  }

  *outRect = captureRect;
  if (outWindow) *outWindow = targetWindow;
  return true;
}

// Capture region with interactive overlay
HBITMAP CaptureRegionToBitmap(int* width, int* height, int* x, int* y,
                              bool* cancelled, bool selectWindow) {
  RECT captureRect = {};
  if (!SelectCaptureTarget(selectWindow, &captureRect, nullptr, cancelled)) {
    return nullptr;
  }

  const int selWidth = captureRect.right - captureRect.left;
  const int selHeight = captureRect.bottom - captureRect.top;

  // Capture the selected region
  HDC hdcScreen = GetDC(nullptr);
  if (!hdcScreen) {
    return nullptr;
  }

  HDC hdcMemory = CreateCompatibleDC(hdcScreen);
  if (!hdcMemory) {
    ReleaseDC(nullptr, hdcScreen);
    return nullptr;
  }

  HBITMAP hBitmap = CreateCompatibleBitmap(hdcScreen, selWidth, selHeight);
  if (!hBitmap) {
    DeleteDC(hdcMemory);
    ReleaseDC(nullptr, hdcScreen);
    return nullptr;
  }

  HBITMAP hOldBitmap = static_cast<HBITMAP>(SelectObject(hdcMemory, hBitmap));

  // Copy selected region to bitmap
  if (!BitBlt(hdcMemory, 0, 0, selWidth, selHeight, hdcScreen, captureRect.left,
              captureRect.top, SRCCOPY | CAPTUREBLT)) {
    SelectObject(hdcMemory, hOldBitmap);
    DeleteObject(hBitmap);
    DeleteDC(hdcMemory);
    ReleaseDC(nullptr, hdcScreen);
    return nullptr;
  }

  // Restore and cleanup
  SelectObject(hdcMemory, hOldBitmap);
  DeleteDC(hdcMemory);
  ReleaseDC(nullptr, hdcScreen);

  // Set output parameters
  *width = selWidth;
  *height = selHeight;
  *x = captureRect.left;
  *y = captureRect.top;

  return hBitmap;
}

// static
void ScreenshotPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarWindows *registrar) {
  auto channel =
      std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
          registrar->messenger(), "dev.flutter.screenshot",
          &flutter::StandardMethodCodec::GetInstance());

  auto* channel_ptr = channel.get();
  auto plugin = std::make_unique<ScreenshotPlugin>(std::move(channel));

  channel_ptr->SetMethodCallHandler(
      [plugin_pointer = plugin.get()](const auto &call, auto result) {
        plugin_pointer->HandleMethodCall(call, std::move(result));
      });

  registrar->AddPlugin(std::move(plugin));
}

ScreenshotPlugin::ScreenshotPlugin(
    std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> channel)
    : channel_(std::move(channel)) {}

ScreenshotPlugin::~ScreenshotPlugin() {
  if (recorder_.IsRecording()) {
    recorder_.Stop();
  }
  if (message_hwnd_) {
    DestroyWindow(message_hwnd_);
    message_hwnd_ = nullptr;
  }
}

void ScreenshotPlugin::EnsureMessageWindow() {
  if (message_hwnd_) return;
  const wchar_t* kClassName = L"SancScreenshotPluginMsgClass";
  WNDCLASSEX wc = {};
  wc.cbSize = sizeof(WNDCLASSEX);
  wc.lpfnWndProc = MessageWndProc;
  wc.hInstance = GetModuleHandle(nullptr);
  wc.lpszClassName = kClassName;
  RegisterClassEx(&wc);

  message_hwnd_ = CreateWindowEx(0, kClassName, L"", 0, 0, 0, 0, 0,
                                 HWND_MESSAGE, nullptr,
                                 GetModuleHandle(nullptr), this);
}

void ScreenshotPlugin::NotifyRecordingFinished(const RecordingResult& result) {
  {
    std::lock_guard<std::mutex> lock(finished_mutex_);
    finished_result_ = result;
  }
  if (message_hwnd_) {
    PostMessage(message_hwnd_, kMsgRecordingFinished, 0, 0);
  }
}

// static
LRESULT CALLBACK ScreenshotPlugin::MessageWndProc(HWND hwnd, UINT msg,
                                                  WPARAM wParam,
                                                  LPARAM lParam) {
  auto* self = reinterpret_cast<ScreenshotPlugin*>(
      GetWindowLongPtr(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCT*>(lParam);
    SetWindowLongPtr(hwnd, GWLP_USERDATA,
                     reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return TRUE;
  }
  if (msg == kMsgRecordingFinished && self) {
    std::optional<RecordingResult> res;
    {
      std::lock_guard<std::mutex> lock(self->finished_mutex_);
      res = std::move(self->finished_result_);
      self->finished_result_.reset();
    }
    if (res.has_value() && self->channel_) {
      auto map = RecordingResultToMap(*res);
      self->channel_->InvokeMethod(
          "onRecordingFinished",
          std::make_unique<flutter::EncodableValue>(std::move(map)));
    }
    return 0;
  }
  return DefWindowProc(hwnd, msg, wParam, lParam);
}

void ScreenshotPlugin::HandleMethodCall(
    const flutter::MethodCall<flutter::EncodableValue> &method_call,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  if (method_call.method_name().compare("capture") == 0) {
    // Extract parameters
    const auto* arguments = std::get_if<flutter::EncodableMap>(method_call.arguments());
    if (!arguments) {
      result->Error("invalid_argument", "Arguments must be a map");
      return;
    }
    
    // Get mode parameter
    auto mode_it = arguments->find(flutter::EncodableValue("mode"));
    if (mode_it == arguments->end()) {
      result->Error("invalid_argument", "Missing 'mode' parameter");
      return;
    }
    
    const auto* mode_str = std::get_if<std::string>(&mode_it->second);
    if (!mode_str) {
      result->Error("invalid_argument", "'mode' must be a string");
      return;
    }
    
    // Validate mode
    if (*mode_str != "screen" && *mode_str != "region" &&
        *mode_str != "window") {
      result->Error("invalid_argument", "Invalid mode: " + *mode_str);
      return;
    }
    
    // Get includeCursor parameter (optional, default false)
    bool includeCursor = false;
    auto cursor_it = arguments->find(flutter::EncodableValue("includeCursor"));
    if (cursor_it != arguments->end()) {
      const auto* cursor_bool = std::get_if<bool>(&cursor_it->second);
      if (cursor_bool) {
        includeCursor = *cursor_bool;
      }
    }
    
    // Only implement screen mode for now (US1)
    if (*mode_str == "screen") {
      int width = 0;
      int height = 0;
      
      // Capture screen to bitmap
      HBITMAP hBitmap = CaptureScreenToBitmap(&width, &height, includeCursor);
      if (!hBitmap) {
        result->Error("internal_error", "Failed to capture screen", 
                     flutter::EncodableValue(static_cast<int>(GetLastError())));
        return;
      }
      
      // Encode to PNG
      std::vector<uint8_t> pngBytes = EncodeBitmapToPNG(hBitmap, width, height);
      DeleteObject(hBitmap);
      
      if (pngBytes.empty()) {
        result->Error("internal_error", "Failed to encode PNG");
        return;
      }
      
      // Create result map
      flutter::EncodableMap resultMap;
      resultMap[flutter::EncodableValue("width")] = flutter::EncodableValue(width);
      resultMap[flutter::EncodableValue("height")] = flutter::EncodableValue(height);
      resultMap[flutter::EncodableValue("bytes")] = flutter::EncodableValue(pngBytes);
      
      result->Success(flutter::EncodableValue(resultMap));
    } else if (*mode_str == "region" || *mode_str == "window") {
      int width = 0;
      int height = 0;
      int x = 0;
      int y = 0;
      bool cancelled = false;
      
      // Capture region with overlay
      HBITMAP hBitmap = CaptureRegionToBitmap(
          &width, &height, &x, &y, &cancelled, *mode_str == "window");
      
      if (cancelled || !hBitmap) {
        // User cancelled or invalid selection - return null
        result->Success();  // Success with null value
        return;
      }
      
      // Encode to PNG
      std::vector<uint8_t> pngBytes = EncodeBitmapToPNG(hBitmap, width, height);
      DeleteObject(hBitmap);
      
      if (pngBytes.empty()) {
        result->Error("internal_error", "Failed to encode PNG");
        return;
      }
      
      // Create result map
      flutter::EncodableMap resultMap;
      resultMap[flutter::EncodableValue("width")] = flutter::EncodableValue(width);
      resultMap[flutter::EncodableValue("height")] = flutter::EncodableValue(height);
      resultMap[flutter::EncodableValue("bytes")] = flutter::EncodableValue(pngBytes);
      
      result->Success(flutter::EncodableValue(resultMap));
    } else {
      // Unknown mode
      result->Error("invalid_argument", "Invalid mode: " + *mode_str);
    }
  } else if (method_call.method_name().compare("startRecording") == 0) {
    const auto* arguments =
        std::get_if<flutter::EncodableMap>(method_call.arguments());
    if (!arguments) {
      result->Error("invalid_argument", "Arguments must be a map");
      return;
    }

    auto mode_it = arguments->find(flutter::EncodableValue("mode"));
    auto format_it = arguments->find(flutter::EncodableValue("format"));
    auto path_it = arguments->find(flutter::EncodableValue("outputPath"));
    if (mode_it == arguments->end() || format_it == arguments->end() ||
        path_it == arguments->end()) {
      result->Error("invalid_argument",
                    "Missing required 'mode', 'format', or 'outputPath'");
      return;
    }

    const auto* mode_str = std::get_if<std::string>(&mode_it->second);
    const auto* format_str = std::get_if<std::string>(&format_it->second);
    const auto* path_str = std::get_if<std::string>(&path_it->second);
    if (!mode_str || !format_str || !path_str || path_str->empty()) {
      result->Error("invalid_argument", "Invalid recording arguments");
      return;
    }
    if (*mode_str != "screen" && *mode_str != "region" &&
        *mode_str != "window") {
      result->Error("invalid_argument", "Invalid mode: " + *mode_str);
      return;
    }
    if (*format_str != "mp4" && *format_str != "gif") {
      result->Error("invalid_argument", "Invalid format: " + *format_str);
      return;
    }

    int fps = (*format_str == "gif") ? 10 : 30;
    auto fps_it = arguments->find(flutter::EncodableValue("fps"));
    if (fps_it != arguments->end()) {
      if (const auto* fps_val = std::get_if<int32_t>(&fps_it->second)) {
        fps = *fps_val;
      }
    }

    bool includeAudio = (*format_str == "mp4");
    auto audio_it = arguments->find(flutter::EncodableValue("includeAudio"));
    if (audio_it != arguments->end()) {
      if (const auto* audio_val = std::get_if<bool>(&audio_it->second)) {
        includeAudio = *audio_val;
      }
    }

    bool includeCursor = true;
    auto cursor_it = arguments->find(flutter::EncodableValue("includeCursor"));
    if (cursor_it != arguments->end()) {
      if (const auto* cursor_val = std::get_if<bool>(&cursor_it->second)) {
        includeCursor = *cursor_val;
      }
    }

    RecordingConfig config;
    config.format = (*format_str == "gif") ? RecordingFormat::kGif
                                           : RecordingFormat::kMp4;
    config.fps = fps;
    config.includeAudio = includeAudio;
    config.includeCursor = includeCursor;
    config.outputPath = Utf8ToWide(*path_str);

    if (*mode_str == "screen") {
      SetProcessDPIAware();
      const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
      const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
      const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
      const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
      config.captureRect = {vx, vy, vx + vw, vy + vh};
    } else {
      bool cancelled = false;
      HWND targetWindow = nullptr;
      if (!SelectCaptureTarget(*mode_str == "window", &config.captureRect,
                               &targetWindow, &cancelled)) {
        if (cancelled) {
          result->Success();  // Cancelled -> null
        } else {
          result->Error("internal_error", "Failed to select recording region");
        }
        return;
      }
      config.targetWindow = targetWindow;
    }

    EnsureMessageWindow();
    std::string startError;
    if (!recorder_.Start(
            config,
            [this](const RecordingResult& res) {
              this->NotifyRecordingFinished(res);
            },
            &startError)) {
      result->Error("internal_error", startError);
      return;
    }

    flutter::EncodableMap startedMap;
    startedMap[flutter::EncodableValue("outputPath")] =
        flutter::EncodableValue(*path_str);
    startedMap[flutter::EncodableValue("width")] = flutter::EncodableValue(
        static_cast<int>(config.captureRect.right - config.captureRect.left));
    startedMap[flutter::EncodableValue("height")] = flutter::EncodableValue(
        static_cast<int>(config.captureRect.bottom - config.captureRect.top));
    result->Success(flutter::EncodableValue(startedMap));
  } else if (method_call.method_name().compare("stopRecording") == 0) {
    if (!recorder_.IsRecording()) {
      result->Success();
      return;
    }
    RecordingResult res = recorder_.Stop();
    result->Success(flutter::EncodableValue(RecordingResultToMap(res)));
  } else {
    result->NotImplemented();
  }
}

}  // namespace screenshot
