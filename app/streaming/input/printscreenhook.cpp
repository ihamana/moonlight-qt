#include "printscreenhook.h"

#include "SDL_compat.h"

#include <QSemaphore>
#include <QThread>

#include <qt_windows.h>

// Windows delays all keyboard input until the hook returns, so it runs on its own
// thread instead of the main thread, which can be busy with the renderer.
class PrintScreenHook::HookThread : public QThread
{
public:
    HookThread() : m_ThreadId(0)
    {
        setObjectName("Print Screen Hook");
    }

    void startAndWait()
    {
        start(QThread::TimeCriticalPriority);
        m_Ready.acquire();
    }

    void stop()
    {
        PostThreadMessageW(m_ThreadId, WM_QUIT, 0, 0);
        wait();
    }

private:
    void run() override
    {
        // Create the message queue before anyone can post to it
        MSG message;
        PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        m_ThreadId = GetCurrentThreadId();
        s_KeyDown = false;

        const HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, hookProc, GetModuleHandleW(nullptr), 0);
        if (hook == nullptr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Unable to capture the Print Screen key: %lu",
                        GetLastError());
        }
        m_Ready.release();

        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            DispatchMessageW(&message);
        }

        if (hook != nullptr) {
            UnhookWindowsHookEx(hook);
        }
    }

    static bool isStreamFocused()
    {
        // The other windows of this process are hidden or minimized during the stream
        DWORD processId = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &processId);
        return processId == GetCurrentProcessId();
    }

    static void pushKeyEvent(bool pressed)
    {
        SDL_Event event = {};
        event.type = pressed ? SDL_KEYDOWN : SDL_KEYUP;
        event.key.timestamp = SDL_GetTicks();
        event.key.state = pressed ? SDL_PRESSED : SDL_RELEASED;
        event.key.keysym.scancode = SDL_SCANCODE_PRINTSCREEN;
        event.key.keysym.sym = SDLK_PRINTSCREEN;
        event.key.keysym.mod = (Uint16)SDL_GetModState();
        SDL_PushEvent(&event);
    }

    static LRESULT CALLBACK hookProc(int code, WPARAM wParam, LPARAM lParam)
    {
        const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (code == HC_ACTION && key->vkCode == VK_SNAPSHOT) {
            if (key->flags & LLKHF_UP) {
                if (s_KeyDown) {
                    s_KeyDown = false;
                    pushKeyEvent(false);
                    return 1;
                }
            }
            else if (s_KeyDown) {
                // Ignore repeated events until the key is released
                return 1;
            }
            // Win+Print Screen stays on this PC like other shortcuts with the Windows key
            else if (isStreamFocused() && !((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000)) {
                s_KeyDown = true;
                pushKeyEvent(true);
                return 1;
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    static bool s_KeyDown;

    DWORD m_ThreadId;
    QSemaphore m_Ready;
};

bool PrintScreenHook::HookThread::s_KeyDown = false;

PrintScreenHook::PrintScreenHook() : m_Thread(new HookThread())
{
    m_Thread->startAndWait();
}

PrintScreenHook::~PrintScreenHook()
{
    m_Thread->stop();
}
