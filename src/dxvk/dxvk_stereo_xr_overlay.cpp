// Win32 only: native (non-Windows) builds use the stub in the header.
#ifdef _WIN32

#include "dxvk_stereo_xr_overlay.h"

#include "../util/log/log.h"
#include "../util/util_string.h"

namespace dxvk {

  static const wchar_t* OverlayClassName = L"DxvkStereoXrOverlay";

  // WinEvent callbacks carry no user data. They run on the overlay
  // thread, which serves exactly one overlay.
  static thread_local DxvkStereoXrOverlay* g_threadOverlay = nullptr;


  DxvkStereoXrOverlay::~DxvkStereoXrOverlay() {
    if (m_thread)
      ::CloseHandle(m_thread);

    if (m_ready)
      ::CloseHandle(m_ready);
  }


  void DxvkStereoXrOverlay::start(HWND gameWindow) {
    m_game  = gameWindow;
    m_ready = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);

    if (!m_ready)
      return;

    // The thread runs code from this DLL, so it holds a reference on it
    // and drops it as the very last thing it does.
    HMODULE module = nullptr;

    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
          reinterpret_cast<LPCWSTR>(&DxvkStereoXrOverlay::threadMain), &module))
      return;

    m_thread = ::CreateThread(nullptr, 0, &DxvkStereoXrOverlay::threadMain, this, 0, &m_threadId);

    if (!m_thread) {
      ::FreeLibrary(module);
      return;
    }
  }


  HWND DxvkStereoXrOverlay::wait() {
    if (!m_thread)
      return nullptr;

    // Creating a window owned by the game window sends messages to the
    // game window's thread, which may be this one: keep handling sent
    // messages while waiting. The timeout guards against a hung owner.
    ULONGLONG deadline = ::GetTickCount64() + 5000;

    for (ULONGLONG now = ::GetTickCount64(); now < deadline; now = ::GetTickCount64()) {
      DWORD result = ::MsgWaitForMultipleObjectsEx(1, &m_ready, DWORD(deadline - now), QS_SENDMESSAGE, 0);

      if (result != WAIT_OBJECT_0 + 1)
        break;

      MSG msg;
      ::PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
    }

    HWND overlay = m_overlay.load();

    if (!overlay) {
      Logger::warn(str::format("DxvkStereoXrOverlay: No overlay for window ", reinterpret_cast<uintptr_t>(m_game),
        ": ", ::WaitForSingleObject(m_ready, 0) == WAIT_OBJECT_0 ? "CreateWindowEx failed, error " : "timed out waiting for the overlay thread, error ",
        m_error, ", game window ", ::IsWindow(m_game) ? "valid" : "INVALID",
        ", owner thread ", ::GetWindowThreadProcessId(m_game, nullptr), ", this thread ", ::GetCurrentThreadId()));
    }

    return overlay;
  }


  void DxvkStereoXrOverlay::destroy(bool wait) {
    HWND hwnd = m_overlay.exchange(nullptr);

    if (hwnd)
      ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
    else if (m_threadId)
      ::PostThreadMessageW(m_threadId, WM_QUIT, 0, 0);

    if (wait && m_thread)
      ::WaitForSingleObject(m_thread, 2000);
  }


  void DxvkStereoXrOverlay::followGameWindow() {
    HWND hwnd = m_overlay.load();

    // A minimized owner hides its owned popups by itself
    if (!hwnd || ::IsIconic(m_game))
      return;

    RECT client;

    if (!::GetClientRect(m_game, &client) || client.right <= 0 || client.bottom <= 0)
      return;

    POINT origin = { 0, 0 };
    ::ClientToScreen(m_game, &origin);
    ::SetWindowPos(hwnd, nullptr, origin.x, origin.y, client.right, client.bottom,
      SWP_NOZORDER | SWP_NOACTIVATE);
  }


  LRESULT CALLBACK DxvkStereoXrOverlay::windowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
      case WM_NCHITTEST:
        // Every click falls through to the game window underneath
        return HTTRANSPARENT;

      case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

      case WM_SETCURSOR:
        // Never touch the cursor: the game decides (often hidden in play)
        return TRUE;

      case WM_CLOSE:
        ::DestroyWindow(hwnd);
        return 0;

      case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;

      default:
        return ::DefWindowProcW(hwnd, msg, wparam, lparam);
    }
  }


  void CALLBACK DxvkStereoXrOverlay::winEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
      LONG idObject, LONG idChild, DWORD, DWORD) {
    DxvkStereoXrOverlay* self = g_threadOverlay;

    if (!self || hwnd != self->m_game || idObject != OBJID_WINDOW || idChild != CHILDID_SELF)
      return;

    HWND overlay = self->m_overlay.load();

    switch (event) {
      case EVENT_OBJECT_LOCATIONCHANGE:
        self->followGameWindow();
        break;

      case EVENT_SYSTEM_MOVESIZESTART:
      case EVENT_SYSTEM_MOVESIZEEND:
        // The display processor watches its own window for the move/size
        // bracket to keep the weave aligned during a drag; the user drags
        // the game window, so forward the bracket.
        if (overlay)
          ::SendMessageW(overlay, event == EVENT_SYSTEM_MOVESIZESTART ? WM_ENTERSIZEMOVE : WM_EXITSIZEMOVE, 0, 0);
        break;

      default:
        break;
    }
  }


  DWORD WINAPI DxvkStereoXrOverlay::threadMain(LPVOID param) {
    auto self = static_cast<DxvkStereoXrOverlay*>(param);

    HMODULE module = nullptr;
    ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
      reinterpret_cast<LPCWSTR>(&DxvkStereoXrOverlay::threadMain), &module);

    g_threadOverlay = self;

    // Physical pixels whatever the game's DPI awareness: the runtime sizes
    // its output from this window.
    using PFN_SetThreadDpiAwarenessContext = DPI_AWARENESS_CONTEXT (WINAPI *)(DPI_AWARENESS_CONTEXT);
    auto setDpiContext = reinterpret_cast<PFN_SetThreadDpiAwarenessContext>(
      ::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"));

    if (setDpiContext)
      setDpiContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc   = &DxvkStereoXrOverlay::windowProc;
    wc.hInstance     = module;
    wc.hCursor       = nullptr;
    wc.lpszClassName = OverlayClassName;
    ::RegisterClassExW(&wc);

    RECT client = { };
    ::GetClientRect(self->m_game, &client);

    POINT origin = { 0, 0 };
    ::ClientToScreen(self->m_game, &origin);

    // NOREDIRECTIONBITMAP: the window shows only what the runtime presents
    // into it. Owned by the game window: stays above it, minimizes with it
    // and goes away with it.
    HWND hwnd = ::CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
      OverlayClassName, L"DXVK stereo (DisplayXR)", WS_POPUP | WS_VISIBLE,
      origin.x, origin.y, client.right > 0 ? client.right : 1, client.bottom > 0 ? client.bottom : 1,
      self->m_game, nullptr, module, nullptr);

    self->m_overlay.store(hwnd);

    if (!hwnd)
      self->m_error = ::GetLastError();

    HWINEVENTHOOK hooks[2] = { };

    if (hwnd) {
      DWORD pid = ::GetCurrentProcessId();
      hooks[0] = ::SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
        nullptr, &DxvkStereoXrOverlay::winEventProc, pid, 0, WINEVENT_OUTOFCONTEXT);
      hooks[1] = ::SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND,
        nullptr, &DxvkStereoXrOverlay::winEventProc, pid, 0, WINEVENT_OUTOFCONTEXT);
    }

    ::SetEvent(self->m_ready);

    if (hwnd) {
      MSG msg;

      while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
      }
    }

    for (HWINEVENTHOOK hook : hooks) {
      if (hook)
        ::UnhookWinEvent(hook);
    }

    ::UnregisterClassW(OverlayClassName, module);
    g_threadOverlay = nullptr;
    ::FreeLibraryAndExitThread(module, 0);
    return 0;
  }

}

#endif
