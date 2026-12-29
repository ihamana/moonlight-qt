#pragma once

#include <memory>

// Forwards the Print Screen key to the host while the stream has focus. Windows
// and screenshot tools on this PC would otherwise handle it before our window does.
class PrintScreenHook
{
public:
    PrintScreenHook();
    ~PrintScreenHook();

    PrintScreenHook(const PrintScreenHook&) = delete;
    PrintScreenHook& operator=(const PrintScreenHook&) = delete;

private:
    class HookThread;
    std::unique_ptr<HookThread> m_Thread;
};
