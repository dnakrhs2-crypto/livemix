#include "StudioKeys.h"

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace gocue::livemix::studio
{
#if JUCE_WINDOWS
namespace
{
thread_local bool numberPadReturn = false;

LRESULT CALLBACK observeReturn (int code, WPARAM action, LPARAM data)
{
    if (code == HC_ACTION && action == PM_REMOVE)
    {
        const auto& msg = *reinterpret_cast<const MSG*> (data);
        if ((msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) && msg.wParam == VK_RETURN)
            numberPadReturn = (msg.lParam & (1 << 24)) != 0;
    }
    return CallNextHookEx (nullptr, code, action, data);
}
}
#endif

StudioReturnKeyHook::StudioReturnKeyHook()
{
   #if JUCE_WINDOWS
    numberPadReturn = false;
    hook = SetWindowsHookExW (WH_GETMESSAGE, observeReturn, nullptr, GetCurrentThreadId());
   #endif
}

StudioReturnKeyHook::~StudioReturnKeyHook()
{
   #if JUCE_WINDOWS
    if (hook) UnhookWindowsHookEx (static_cast<HHOOK> (hook));
   #endif
}

bool StudioReturnKeyHook::lastReturnWasNumberPad() const noexcept
{
   #if JUCE_WINDOWS
    return hook && numberPadReturn;
   #else
    return false;
   #endif
}
}
