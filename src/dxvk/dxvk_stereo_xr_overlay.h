#pragma once

#include <atomic>

#include <windows.h>

namespace dxvk {

#ifdef _WIN32

  /**
   * \brief Window the OpenXR runtime presents the woven image into
   *
   * Native Windows, XR_DXR_win32_window_binding. The game window already
   * carries DXVK's swap chain, so the runtime gets a window of its own: a
   * borderless popup owned by the game window, covering its client area.
   * It never activates and is transparent to hit-testing, so keyboard and
   * mouse input keep going to the game. It lives on its own thread with
   * its own message loop, independent of the game's message pump.
   */
  class DxvkStereoXrOverlay {

  public:

    ~DxvkStereoXrOverlay();

    /**
     * \brief Starts creating the overlay over a window, without waiting
     *
     * Creating a window owned by the game window needs the game window's
     * thread. Engines that block that thread on the render thread (Unreal)
     * deadlock a wait from Present, so creation starts early and \ref wait
     * collects the result later.
     * \param [in] gameWindow Window to cover
     */
    void start(HWND gameWindow);

    /**
     * \brief Waits for the overlay started by \ref start
     * \returns The overlay window, or \c nullptr
     */
    HWND wait();

    /**
     * \brief Destroys the overlay and stops its thread
     * \param [in] wait Wait for the thread; false under the loader lock
     */
    void destroy(bool wait);

    HWND window() const {
      return m_overlay.load();
    }

  private:

    HWND              m_game     = nullptr;
    std::atomic<HWND> m_overlay  = { nullptr };
    HANDLE            m_thread   = nullptr;
    DWORD             m_threadId = 0;
    HANDLE            m_ready    = nullptr;
    DWORD             m_error    = 0;

    void followGameWindow();

    static DWORD WINAPI threadMain(LPVOID param);

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    static void CALLBACK winEventProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
      LONG idObject, LONG idChild, DWORD thread, DWORD time);

  };

#else

  /**
   * \brief Overlay stand-in for native (non-Windows) builds
   *
   * There is no Win32 window to cover and no window binding: no overlay
   * is ever created, so the runtime would present into its own window.
   */
  class DxvkStereoXrOverlay {

  public:

    void start(HWND) { }

    HWND wait() {
      return nullptr;
    }

    void destroy(bool) { }

    HWND window() const {
      return nullptr;
    }

  };

#endif

}
