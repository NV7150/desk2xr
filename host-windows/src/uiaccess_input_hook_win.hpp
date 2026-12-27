#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000006
#endif

#include <windows.h>

#include "input.hpp"
#include "sys_bridge_win.hpp"
#include "qos_win.hpp"
#include "logger_win.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace desk2xr {

inline std::wstring uiaccess_input_hook_shm_name(DWORD pid) {
    return L"Local\\Desk2XRInputHookShm_" + std::to_wstring(pid);
}

inline std::wstring uiaccess_input_hook_ready_event_name(DWORD pid) {
    return L"Local\\Desk2XRInputHookReady_" + std::to_wstring(pid);
}

inline std::wstring uiaccess_input_hook_stop_event_name(DWORD pid) {
    return L"Local\\Desk2XRInputHookStop_" + std::to_wstring(pid);
}

inline std::wstring uiaccess_input_hook_exited_event_name(DWORD pid) {
    return L"Local\\Desk2XRInputHookExited_" + std::to_wstring(pid);
}

inline std::wstring uiaccess_input_hook_data_event_name(DWORD pid) {
    return L"Local\\Desk2XRInputHookData_" + std::to_wstring(pid);
}

enum UiAccessInputEventKind : uint8_t {
    UIAIH_EV_RAW_MOUSE   = 1,
    UIAIH_EV_KB_UHID_KEY = 2,
    UIAIH_EV_KB_RAW_KEY  = 3,
    UIAIH_EV_KB_CMD      = 4,
};

enum UiAccessInputSubCmd : uint8_t {
    UIAIH_CMD_HOST_STOP       = 1,
    UIAIH_CMD_SUMMON_LAUNCHER = 2,
    UIAIH_CMD_OPEN_AURA_VOICE = 3,
    UIAIH_CMD_LOCK_PC         = 4,
    UIAIH_CMD_LOCAL_WIN_KEY   = 5,
    UIAIH_CMD_RECLAIM_FOCUS   = 6,
    UIAIH_CMD_EDITOR_CHANGED  = 7,
};

enum UiAccessInputStateFlags : uint32_t {
    UIAIH_FLAG_SESSION_ACTIVE          = 1u << 0,
    UIAIH_FLAG_UHID_CONNECTED          = 1u << 1,
    UIAIH_FLAG_STREAM_FOCUSED          = 1u << 2,
    UIAIH_FLAG_LOCAL_CURSOR_LOCKED     = 1u << 3,
    UIAIH_FLAG_XR_REMOTE_STREAM_FOCUS  = 1u << 4,
    UIAIH_FLAG_XR_EDITOR_ACTIVE        = 1u << 5,
    UIAIH_FLAG_GLOBAL_WIN_H_ENABLED    = 1u << 6,
    UIAIH_FLAG_IS_JIS106_KB            = 1u << 7,
    UIAIH_FLAG_STOP_BTN_VISIBLE        = 1u << 8,
};

enum UiAccessInputKeyFlags : uint16_t {
    UIAIH_KEY_DOWN = 1u << 0,
    UIAIH_KEY_EXT  = 1u << 1,
    UIAIH_KEY_TAP  = 1u << 2,
};

#pragma pack(push, 4)
struct UiAccessInputEvent {
    uint8_t kind = 0;
    uint8_t subCmd = 0;
    uint16_t flags = 0;
    int32_t dx = 0;
    int32_t dy = 0;
    uint16_t usFlags = 0;
    uint16_t usButtonFlags = 0;
    uint16_t usButtonData = 0;
    uint16_t reserved16 = 0;
    uint32_t vkCode = 0;
    uint32_t scanCode = 0;
    uint32_t pad = 0;
};
#pragma pack(pop)

static_assert(sizeof(UiAccessInputEvent) == 32, "UiAccessInputEvent must be 32 bytes");

struct alignas(64) UiAccessInputHookShm {
    static constexpr uint32_t kShmMagic = 0x48493244u; // 'D2IH'
    static constexpr uint32_t kShmVersion = 1u;
    static constexpr uint32_t kRingCapacity = 512u;
    static constexpr uint32_t kRingMask = kRingCapacity - 1u;

    uint32_t magic = 0;
    uint32_t version = 0;
    std::atomic<uint32_t> stateFlags{ 0 };
    std::atomic<uint32_t> resetEpoch{ 0 };
    std::atomic<uint64_t> captureHwndVal{ 0 };
    std::atomic<int32_t> stopBtnLeft{ 0 };
    std::atomic<int32_t> stopBtnTop{ 0 };
    std::atomic<int32_t> stopBtnRight{ 0 };
    std::atomic<int32_t> stopBtnBottom{ 0 };
    std::atomic<uint32_t> droppedEvents{ 0 };
    std::atomic<uint32_t> helperStatus{ 0 };
    std::atomic<uint32_t> helperWinErr{ 0 };

    alignas(64) std::atomic<uint32_t> writeIdx{ 0 };
    alignas(64) std::atomic<uint32_t> readIdx{ 0 };
    alignas(64) UiAccessInputEvent ring[kRingCapacity]{};

    void init_header() {
        magic = kShmMagic;
        version = kShmVersion;
        stateFlags.store(0, std::memory_order_relaxed);
        resetEpoch.store(0, std::memory_order_relaxed);
        captureHwndVal.store(0, std::memory_order_relaxed);
        stopBtnLeft.store(0, std::memory_order_relaxed);
        stopBtnTop.store(0, std::memory_order_relaxed);
        stopBtnRight.store(0, std::memory_order_relaxed);
        stopBtnBottom.store(0, std::memory_order_relaxed);
        droppedEvents.store(0, std::memory_order_relaxed);
        helperStatus.store(0, std::memory_order_relaxed);
        helperWinErr.store(0, std::memory_order_relaxed);
        writeIdx.store(0, std::memory_order_relaxed);
        readIdx.store(0, std::memory_order_relaxed);
    }

    void reset_ring() {
        writeIdx.store(0, std::memory_order_release);
        readIdx.store(0, std::memory_order_release);
        droppedEvents.store(0, std::memory_order_relaxed);
    }

    bool try_push(const UiAccessInputEvent& ev) {
        const uint32_t w = writeIdx.load(std::memory_order_relaxed);
        const uint32_t r = readIdx.load(std::memory_order_acquire);
        if ((w - r) >= kRingCapacity) {
            droppedEvents.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        ring[w & kRingMask] = ev;
        writeIdx.store(w + 1u, std::memory_order_release);
        return true;
    }

    bool try_pop(UiAccessInputEvent& outEv) {
        const uint32_t r = readIdx.load(std::memory_order_relaxed);
        const uint32_t w = writeIdx.load(std::memory_order_acquire);
        if (r == w) {
            return false;
        }
        outEv = ring[r & kRingMask];
        readIdx.store(r + 1u, std::memory_order_release);
        return true;
    }
};

namespace uiaccess_input_hook_detail {

inline int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
}

inline bool is_modifier_vk_hook(DWORD vk) {
    return vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
           vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
           vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL ||
           vk == VK_NUMLOCK || vk == VK_SCROLL;
}

inline uint8_t mouse_btn_bit(WPARAM wp, const MSLLHOOKSTRUCT* ms, bool& outIsDown, bool& outIsUp) {
    outIsDown = false;
    outIsUp = false;
    switch (wp) {
        case WM_LBUTTONDOWN: outIsDown = true; return 0x01u;
        case WM_LBUTTONUP:   outIsUp   = true; return 0x01u;
        case WM_RBUTTONDOWN: outIsDown = true; return 0x02u;
        case WM_RBUTTONUP:   outIsUp   = true; return 0x02u;
        case WM_MBUTTONDOWN: outIsDown = true; return 0x04u;
        case WM_MBUTTONUP:   outIsUp   = true; return 0x04u;
        case WM_XBUTTONDOWN:
            outIsDown = true;
            return (ms && HIWORD(ms->mouseData) == XBUTTON2) ? 0x10u : 0x08u;
        case WM_XBUTTONUP:
            outIsUp = true;
            return (ms && HIWORD(ms->mouseData) == XBUTTON2) ? 0x10u : 0x08u;
        default:
            return 0u;
    }
}

struct HelperState {
    UiAccessInputHookShm* shm = nullptr;
    HANDLE hData = nullptr;
    std::atomic<uint32_t> seenResetEpoch{ 0 };
    std::atomic<uint8_t> hookModMask{ 0 };
    std::atomic<uint8_t> localPassedModMask{ 0 };
    std::atomic<uint8_t> llSwallowedMouseBtnMask{ 0 };
    std::atomic<int64_t> suppressWinUpUntilMs{ 0 };

    void sync_reset_epoch() {
        if (!shm) return;
        const uint32_t cur = shm->resetEpoch.load(std::memory_order_acquire);
        const uint32_t prev = seenResetEpoch.exchange(cur, std::memory_order_acq_rel);
        if (cur != prev) {
            hookModMask.store(0, std::memory_order_relaxed);
            localPassedModMask.store(0, std::memory_order_relaxed);
            llSwallowedMouseBtnMask.store(0, std::memory_order_relaxed);
            suppressWinUpUntilMs.store(0, std::memory_order_relaxed);
        }
    }

    void push_event(const UiAccessInputEvent& ev) const {
        if (!shm) return;
        if (shm->try_push(ev) && hData) {
            SetEvent(hData);
        }
    }

    void release_local_passed_modifiers() {
        const uint8_t mask = localPassedModMask.exchange(0, std::memory_order_relaxed);
        if (mask == 0) return;
        struct ModSpec { uint8_t bit; WORD vk; bool ext; };
        static constexpr ModSpec kSpecs[] = {
            { 0x01u, VK_LSHIFT,   false },
            { 0x02u, VK_RSHIFT,   true  },
            { 0x04u, VK_LCONTROL, false },
            { 0x08u, VK_RCONTROL, true  },
            { 0x10u, VK_LMENU,    false },
            { 0x20u, VK_RMENU,    true  },
            { 0x40u, VK_LWIN,     true  },
            { 0x80u, VK_RWIN,     true  },
        };
        INPUT seq[10]{};
        UINT n = 0;
        if ((mask & 0xC0u) != 0) {
            seq[n].type = INPUT_KEYBOARD;
            seq[n].ki.wVk = 0xFF;
            seq[n].ki.dwFlags = KEYEVENTF_KEYUP;
            ++n;
        }
        for (const auto& s : kSpecs) {
            if ((mask & s.bit) == 0) continue;
            seq[n].type = INPUT_KEYBOARD;
            seq[n].ki.wVk = s.vk;
            seq[n].ki.wScan = static_cast<WORD>(MapVirtualKeyW(s.vk, MAPVK_VK_TO_VSC));
            seq[n].ki.dwFlags = KEYEVENTF_KEYUP | (s.ext ? KEYEVENTF_EXTENDEDKEY : 0u);
            ++n;
        }
        if (n > 0) {
            SendInput(n, seq, sizeof(INPUT));
        }
    }
};

inline HelperState*& helper_state_ptr() {
    static HelperState* p = nullptr;
    return p;
}

inline LRESULT CALLBACK HelperKbProc(int nCode, WPARAM wp, LPARAM lp) {
    HelperState* st = helper_state_ptr();
    if (nCode == HC_ACTION && st && st->shm) {
        st->sync_reset_epoch();
        const uint32_t flags = st->shm->stateFlags.load(std::memory_order_acquire);
        if ((flags & UIAIH_FLAG_SESSION_ACTIVE) == 0) {
            return CallNextHookEx(nullptr, nCode, wp, lp);
        }
        const KBDLLHOOKSTRUCT* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        if ((kb->flags & LLKHF_INJECTED) != 0) {
            return CallNextHookEx(nullptr, nCode, wp, lp);
        }
        const bool isDown = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
        const bool isUp = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
        uint8_t modBit = 0;
        if (isDown || isUp) {
            if (kb->vkCode == VK_LSHIFT) modBit = 0x01;
            else if (kb->vkCode == VK_RSHIFT) modBit = 0x02;
            else if (kb->vkCode == VK_SHIFT) modBit = 0x03;
            else if (kb->vkCode == VK_LCONTROL) modBit = 0x04;
            else if (kb->vkCode == VK_RCONTROL) modBit = 0x08;
            else if (kb->vkCode == VK_CONTROL) modBit = 0x0C;
            else if (kb->vkCode == VK_LMENU) modBit = 0x10;
            else if (kb->vkCode == VK_RMENU) modBit = 0x20;
            else if (kb->vkCode == VK_MENU) modBit = 0x30;
            else if (kb->vkCode == VK_LWIN) modBit = 0x40;
            else if (kb->vkCode == VK_RWIN) modBit = 0x80;
            if (modBit != 0) {
                uint8_t cur = st->hookModMask.load(std::memory_order_relaxed);
                uint8_t next = isDown ? static_cast<uint8_t>(cur | modBit) : static_cast<uint8_t>(cur & ~modBit);
                st->hookModMask.store(next, std::memory_order_relaxed);
            }
        }
        const bool streamFocused = (flags & UIAIH_FLAG_STREAM_FOCUSED) != 0;
        const bool globalWinH = (flags & UIAIH_FLAG_GLOBAL_WIN_H_ENABLED) != 0;
        const int64_t nowMs = steady_now_ms();

        if (isDown) {
            const uint8_t mods = st->hookModMask.load(std::memory_order_relaxed);
            const bool ctrl = ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) || ((mods & 0x0Cu) != 0);
            const bool alt = ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) || ((mods & 0x30u) != 0);
            const bool shift = ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) || ((mods & 0x03u) != 0);
            const bool win = ((GetAsyncKeyState(VK_LWIN) & 0x8000) != 0) ||
                             ((GetAsyncKeyState(VK_RWIN) & 0x8000) != 0) ||
                             ((mods & 0xC0u) != 0);
            if (kb->vkCode == 'K' && ctrl && alt) {
                UiAccessInputEvent ev{};
                ev.kind = UIAIH_EV_KB_CMD;
                ev.subCmd = UIAIH_CMD_HOST_STOP;
                st->push_event(ev);
                return 1;
            }
            if (kb->vkCode == VK_HOME && ctrl && alt && shift) {
                UiAccessInputEvent ev{};
                ev.kind = UIAIH_EV_KB_CMD;
                ev.subCmd = UIAIH_CMD_SUMMON_LAUNCHER;
                st->push_event(ev);
                return 1;
            }
            if (kb->vkCode == 'H' && win && !ctrl && !alt && !shift && globalWinH) {
                st->suppressWinUpUntilMs.store(nowMs + 3000, std::memory_order_relaxed);
                UiAccessInputEvent ev{};
                ev.kind = UIAIH_EV_KB_CMD;
                ev.subCmd = UIAIH_CMD_OPEN_AURA_VOICE;
                st->push_event(ev);
                return 1;
            }
            if (kb->vkCode == 'L' && ctrl && alt && shift && !win && streamFocused) {
                UiAccessInputEvent ev{};
                ev.kind = UIAIH_EV_KB_CMD;
                ev.subCmd = UIAIH_CMD_LOCK_PC;
                st->push_event(ev);
                return 1;
            }
        }
        const int64_t supUntil = st->suppressWinUpUntilMs.load(std::memory_order_relaxed);
        if (isUp && kb->vkCode == 'H' && supUntil > 0 && nowMs <= supUntil) {
            return 1;
        }
        if (isUp && (kb->vkCode == VK_LWIN || kb->vkCode == VK_RWIN) && supUntil > 0 && nowMs <= supUntil) {
            st->suppressWinUpUntilMs.store(0, std::memory_order_relaxed);
            INPUT dummy[2]{};
            dummy[0].type = INPUT_KEYBOARD;
            dummy[0].ki.wVk = 0xFF;
            dummy[0].ki.dwFlags = KEYEVENTF_KEYUP;
            dummy[1].type = INPUT_KEYBOARD;
            dummy[1].ki.wVk = static_cast<WORD>(kb->vkCode);
            dummy[1].ki.wScan = static_cast<WORD>(MapVirtualKeyW(kb->vkCode, MAPVK_VK_TO_VSC));
            dummy[1].ki.dwFlags = KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY;
            SendInput(2, dummy, sizeof(INPUT));
            return 1;
        }

        if ((isDown || isUp) && (kb->vkCode == VK_LWIN || kb->vkCode == VK_RWIN)) {
            UiAccessInputEvent ev{};
            ev.kind = UIAIH_EV_KB_CMD;
            ev.subCmd = UIAIH_CMD_LOCAL_WIN_KEY;
            st->push_event(ev);
        }

        HWND capHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(st->shm->captureHwndVal.load(std::memory_order_relaxed)));
        if (streamFocused) {
            if (modBit != 0) {
                uint8_t lcur = st->localPassedModMask.load(std::memory_order_relaxed);
                uint8_t lnext = isDown ? static_cast<uint8_t>(lcur | modBit) : static_cast<uint8_t>(lcur & ~modBit);
                st->localPassedModMask.store(lnext, std::memory_order_relaxed);
            }
            if (capHwnd && GetForegroundWindow() == capHwnd) {
                UiAccessInputEvent ev{};
                ev.kind = UIAIH_EV_KB_CMD;
                ev.subCmd = UIAIH_CMD_EDITOR_CHANGED;
                st->push_event(ev);
            }
            return CallNextHookEx(nullptr, nCode, wp, lp);
        }

        if (st->localPassedModMask.load(std::memory_order_relaxed) != 0) {
            st->release_local_passed_modifiers();
        }

        const bool remoteStream = (flags & UIAIH_FLAG_XR_REMOTE_STREAM_FOCUS) != 0;
        if (remoteStream) {
            if (isDown || isUp) {
                const uint32_t vk = kb->vkCode & 0xFFu;
                const uint32_t sc = kb->scanCode & 0xFFu;
                const bool ext = normalize_ps2_scancode_extended(
                    static_cast<uint16_t>(vk),
                    static_cast<uint16_t>(sc),
                    (kb->flags & LLKHF_EXTENDED) != 0
                );
                const bool isJis106 = (flags & UIAIH_FLAG_IS_JIS106_KB) != 0;
                if (is_jis_nls_nonbreak_key(vk, sc, isJis106)) {
                    if (isUp) return 1;
                    UiAccessInputEvent ev{};
                    ev.kind = UIAIH_EV_KB_RAW_KEY;
                    ev.vkCode = vk;
                    ev.scanCode = sc;
                    ev.flags = static_cast<uint16_t>(UIAIH_KEY_DOWN | UIAIH_KEY_TAP | (ext ? UIAIH_KEY_EXT : 0u));
                    st->push_event(ev);
                    return 1;
                }
                UiAccessInputEvent ev{};
                ev.kind = UIAIH_EV_KB_RAW_KEY;
                ev.vkCode = vk;
                ev.scanCode = sc;
                ev.flags = static_cast<uint16_t>((isDown ? UIAIH_KEY_DOWN : 0u) | (ext ? UIAIH_KEY_EXT : 0u));
                st->push_event(ev);
                return 1;
            }
        }

        const bool editorActive = (flags & UIAIH_FLAG_XR_EDITOR_ACTIVE) != 0;
        const bool uhidOn = (flags & UIAIH_FLAG_UHID_CONNECTED) != 0;
        if (editorActive || !uhidOn) {
            if (isDown && capHwnd && GetForegroundWindow() != capHwnd && !is_modifier_vk_hook(kb->vkCode)) {
                UiAccessInputEvent ev{};
                ev.kind = UIAIH_EV_KB_CMD;
                ev.subCmd = UIAIH_CMD_RECLAIM_FOCUS;
                ev.vkCode = kb->vkCode;
                st->push_event(ev);
                return 1;
            }
            return CallNextHookEx(nullptr, nCode, wp, lp);
        }

        if (isDown || isUp) {
            UiAccessInputEvent ev{};
            ev.kind = UIAIH_EV_KB_UHID_KEY;
            ev.vkCode = kb->vkCode;
            ev.scanCode = kb->scanCode;
            ev.flags = isDown ? UIAIH_KEY_DOWN : 0u;
            st->push_event(ev);
            return 1;
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

inline LRESULT CALLBACK HelperMouseProc(int nCode, WPARAM wp, LPARAM lp) {
    HelperState* st = helper_state_ptr();
    if (nCode == HC_ACTION && st && st->shm) {
        st->sync_reset_epoch();
        const uint32_t flags = st->shm->stateFlags.load(std::memory_order_acquire);
        if ((flags & UIAIH_FLAG_SESSION_ACTIVE) == 0 || (flags & UIAIH_FLAG_UHID_CONNECTED) == 0) {
            return CallNextHookEx(nullptr, nCode, wp, lp);
        }
        const MSLLHOOKSTRUCT* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        if ((ms->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0) {
            return CallNextHookEx(nullptr, nCode, wp, lp);
        }
        if ((wp == WM_LBUTTONDOWN || wp == WM_LBUTTONUP) && (flags & UIAIH_FLAG_STOP_BTN_VISIBLE) != 0) {
            RECT sr{
                st->shm->stopBtnLeft.load(std::memory_order_relaxed),
                st->shm->stopBtnTop.load(std::memory_order_relaxed),
                st->shm->stopBtnRight.load(std::memory_order_relaxed),
                st->shm->stopBtnBottom.load(std::memory_order_relaxed),
            };
            if (sr.right > sr.left && sr.bottom > sr.top && PtInRect(&sr, ms->pt)) {
                return CallNextHookEx(nullptr, nCode, wp, lp);
            }
        }
        bool isBtnDown = false;
        bool isBtnUp = false;
        const uint8_t btnBit = mouse_btn_bit(wp, ms, isBtnDown, isBtnUp);
        const bool localCursorLocked = (flags & UIAIH_FLAG_LOCAL_CURSOR_LOCKED) != 0;
        if (localCursorLocked) {
            if (isBtnUp && btnBit != 0) {
                st->llSwallowedMouseBtnMask.fetch_and(static_cast<uint8_t>(~btnBit), std::memory_order_relaxed);
            }
            return CallNextHookEx(nullptr, nCode, wp, lp);
        }
        if (isBtnUp && btnBit != 0) {
            uint8_t prevSwallowed = st->llSwallowedMouseBtnMask.fetch_and(
                static_cast<uint8_t>(~btnBit), std::memory_order_relaxed);
            if ((prevSwallowed & btnBit) == 0) {
                return CallNextHookEx(nullptr, nCode, wp, lp);
            }
        } else if (isBtnDown && btnBit != 0) {
            st->llSwallowedMouseBtnMask.fetch_or(btnBit, std::memory_order_relaxed);
        }
        return 1;
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

inline LRESULT CALLBACK HelperMsgWndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INPUT) {
        HelperState* st = helper_state_ptr();
        if (st && st->shm) {
            const uint32_t flags = st->shm->stateFlags.load(std::memory_order_acquire);
            if ((flags & UIAIH_FLAG_SESSION_ACTIVE) != 0 && (flags & UIAIH_FLAG_UHID_CONNECTED) != 0) {
                UINT sz = 0;
                GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, nullptr, &sz, sizeof(RAWINPUTHEADER));
                if (sz > 0 && sz <= 4096) {
                    uint8_t stackBuf[128]{};
                    std::vector<uint8_t> heapBuf;
                    uint8_t* rawBytes = stackBuf;
                    if (sz > sizeof(stackBuf)) {
                        heapBuf.resize(sz);
                        rawBytes = heapBuf.data();
                    }
                    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, rawBytes, &sz, sizeof(RAWINPUTHEADER)) == sz) {
                        const RAWINPUT* raw = reinterpret_cast<const RAWINPUT*>(rawBytes);
                        if (raw->header.dwType == RIM_TYPEMOUSE && raw->header.hDevice != nullptr) {
                            const RAWMOUSE& rm = raw->data.mouse;
                            UiAccessInputEvent ev{};
                            ev.kind = UIAIH_EV_RAW_MOUSE;
                            ev.usFlags = rm.usFlags;
                            ev.usButtonFlags = rm.usButtonFlags;
                            ev.usButtonData = rm.usButtonData;
                            ev.dx = static_cast<int32_t>(rm.lLastX);
                            ev.dy = static_cast<int32_t>(rm.lLastY);
                            st->push_event(ev);
                        }
                    }
                }
            }
        }
        return 0;
    }
    if (msg == WM_CLOSE) {
        DestroyWindow(hw);
        return 0;
    }
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hw, msg, wp, lp);
}

} // namespace uiaccess_input_hook_detail

inline int run_uiaccess_input_hook_helper(DWORD hostPid) {
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    ScopedThreadQoS hookQos(THREAD_PRIORITY_TIME_CRITICAL);
    if (hostPid == 0) return 1;

    HANDLE hHost = OpenProcess(SYNCHRONIZE, FALSE, hostPid);
    HANDLE hStop = OpenEventW(SYNCHRONIZE, FALSE, uiaccess_input_hook_stop_event_name(hostPid).c_str());
    HANDLE hReady = OpenEventW(EVENT_MODIFY_STATE, FALSE, uiaccess_input_hook_ready_event_name(hostPid).c_str());
    HANDLE hExited = OpenEventW(EVENT_MODIFY_STATE, FALSE, uiaccess_input_hook_exited_event_name(hostPid).c_str());
    HANDLE hData = OpenEventW(EVENT_MODIFY_STATE, FALSE, uiaccess_input_hook_data_event_name(hostPid).c_str());
    HANDLE hShm = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, uiaccess_input_hook_shm_name(hostPid).c_str());
    void* shmView = hShm ? MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(UiAccessInputHookShm)) : nullptr;

    struct CleanupGuard {
        HANDLE hHost = nullptr;
        HANDLE hStop = nullptr;
        HANDLE hReady = nullptr;
        HANDLE hExited = nullptr;
        HANDLE hData = nullptr;
        HANDLE hShm = nullptr;
        void* shmView = nullptr;
        ~CleanupGuard() {
            if (shmView) UnmapViewOfFile(shmView);
            if (hShm) CloseHandle(hShm);
            if (hData) CloseHandle(hData);
            if (hExited) {
                SetEvent(hExited);
                CloseHandle(hExited);
            }
            if (hReady) CloseHandle(hReady);
            if (hStop) CloseHandle(hStop);
            if (hHost) CloseHandle(hHost);
        }
    } guard{ hHost, hStop, hReady, hExited, hData, hShm, shmView };

    if (!hHost || !hStop || !hReady || !hExited || !hData || !shmView) {
        return 1;
    }
    if (WaitForSingleObject(hStop, 0) == WAIT_OBJECT_0) {
        return 0;
    }

    auto* shm = reinterpret_cast<UiAccessInputHookShm*>(shmView);
    if (shm->magic != UiAccessInputHookShm::kShmMagic || shm->version != UiAccessInputHookShm::kShmVersion) {
        return 2;
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    const wchar_t* clsName = L"Desk2XRUiAccessInputHookWnd";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &uiaccess_input_hook_detail::HelperMsgWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = clsName;
    RegisterClassExW(&wc);

    HWND msgHwnd = CreateWindowExW(
        0, clsName, L"Desk2XRUiAccessInputHookWnd", 0,
        0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr
    );
    if (!msgHwnd) {
        shm->helperWinErr.store(GetLastError(), std::memory_order_relaxed);
        shm->helperStatus.store(3u, std::memory_order_release);
        return 3;
    }

    uiaccess_input_hook_detail::HelperState state;
    state.shm = shm;
    state.hData = hData;
    state.seenResetEpoch.store(shm->resetEpoch.load(std::memory_order_acquire), std::memory_order_relaxed);
    uiaccess_input_hook_detail::helper_state_ptr() = &state;

    HHOOK kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, uiaccess_input_hook_detail::HelperKbProc, hInst, 0);
    DWORD kbErr = kbHook ? 0u : GetLastError();
    HHOOK mouseHook = SetWindowsHookExW(WH_MOUSE_LL, uiaccess_input_hook_detail::HelperMouseProc, hInst, 0);
    DWORD mouseErr = mouseHook ? 0u : GetLastError();
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x02;
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = msgHwnd;
    const bool rawMouseOk = (RegisterRawInputDevices(&rid, 1, sizeof(rid)) != FALSE);
    DWORD rawErr = rawMouseOk ? 0u : GetLastError();

    if (!kbHook || !mouseHook || !rawMouseOk) {
        shm->helperWinErr.store(kbErr ? kbErr : (mouseErr ? mouseErr : rawErr), std::memory_order_relaxed);
        shm->helperStatus.store(4u, std::memory_order_release);
        if (rawMouseOk) {
            RAWINPUTDEVICE rem{};
            rem.usUsagePage = 0x01;
            rem.usUsage = 0x02;
            rem.dwFlags = RIDEV_REMOVE;
            rem.hwndTarget = nullptr;
            RegisterRawInputDevices(&rem, 1, sizeof(rem));
        }
        if (mouseHook) UnhookWindowsHookEx(mouseHook);
        if (kbHook) UnhookWindowsHookEx(kbHook);
        uiaccess_input_hook_detail::helper_state_ptr() = nullptr;
        DestroyWindow(msgHwnd);
        return 4;
    }

    HANDLE hLocalDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread watcher([&]() {
        HANDLE waits[3] = { hHost, hStop, hLocalDone };
        const DWORD cnt = hLocalDone ? 3u : 2u;
        WaitForMultipleObjects(cnt, waits, FALSE, INFINITE);
        if (IsWindow(msgHwnd)) {
            PostMessageW(msgHwnd, WM_CLOSE, 0, 0);
        }
    });

    shm->helperWinErr.store(0u, std::memory_order_relaxed);
    shm->helperStatus.store(1u, std::memory_order_release);
    SetEvent(hReady);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (hLocalDone) SetEvent(hLocalDone);
    if (watcher.joinable()) watcher.join();
    if (hLocalDone) CloseHandle(hLocalDone);

    RAWINPUTDEVICE rem{};
    rem.usUsagePage = 0x01;
    rem.usUsage = 0x02;
    rem.dwFlags = RIDEV_REMOVE;
    rem.hwndTarget = nullptr;
    RegisterRawInputDevices(&rem, 1, sizeof(rem));
    UnhookWindowsHookEx(mouseHook);
    UnhookWindowsHookEx(kbHook);
    uiaccess_input_hook_detail::helper_state_ptr() = nullptr;
    return 0;
}

class UiAccessInputHookClient {
public:
    UiAccessInputHookClient() = default;
    ~UiAccessInputHookClient() { stop(); }

    UiAccessInputHookClient(const UiAccessInputHookClient&) = delete;
    UiAccessInputHookClient& operator=(const UiAccessInputHookClient&) = delete;

    bool start(uint32_t initialFlags, HWND captureHwnd, const RECT* stopBtnRect, bool stopBtnVisible) {
        stop();
        if (!SysBridgeClient::instance().is_available()) {
            return false;
        }
        const DWORD selfPid = GetCurrentProcessId();
        m_hReady = CreateEventW(nullptr, TRUE, FALSE, uiaccess_input_hook_ready_event_name(selfPid).c_str());
        m_hStop = CreateEventW(nullptr, TRUE, FALSE, uiaccess_input_hook_stop_event_name(selfPid).c_str());
        m_hExited = CreateEventW(nullptr, TRUE, FALSE, uiaccess_input_hook_exited_event_name(selfPid).c_str());
        m_hData = CreateEventW(nullptr, FALSE, FALSE, uiaccess_input_hook_data_event_name(selfPid).c_str());
        m_hShm = CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
            0, static_cast<DWORD>(sizeof(UiAccessInputHookShm)),
            uiaccess_input_hook_shm_name(selfPid).c_str()
        );
        if (!m_hReady || !m_hStop || !m_hExited || !m_hData || !m_hShm) {
            stop();
            return false;
        }
        void* view = MapViewOfFile(m_hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(UiAccessInputHookShm));
        if (!view) {
            stop();
            return false;
        }
        m_shm = reinterpret_cast<UiAccessInputHookShm*>(view);
        m_shm->init_header();
        update_state(initialFlags, captureHwnd, stopBtnRect, stopBtnVisible);

        ResetEvent(m_hReady);
        ResetEvent(m_hStop);
        ResetEvent(m_hExited);
        ResetEvent(m_hData);

        if (!SysBridgeClient::instance().request_uiaccess_input_hook()) {
            stop();
            return false;
        }

        HANDLE waits[2] = { m_hReady, m_hExited };
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 1200);
        if (wr == WAIT_OBJECT_0 && WaitForSingleObject(m_hExited, 0) != WAIT_OBJECT_0) {
            m_active.store(true, std::memory_order_release);
            return true;
        }
        DESK2XR_LOG_WARN("[kb_bridge] UIAccess input hook helper start failed (wr=%lu status=%u winErr=%u)",
                         static_cast<unsigned long>(wr),
                         m_shm ? m_shm->helperStatus.load(std::memory_order_acquire) : 0u,
                         m_shm ? m_shm->helperWinErr.load(std::memory_order_relaxed) : 0u);
        stop();
        return false;
    }

    void update_state(uint32_t flags, HWND captureHwnd, const RECT* stopBtnRect, bool stopBtnVisible) {
        if (!m_shm) return;
        m_shm->captureHwndVal.store(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(captureHwnd)), std::memory_order_relaxed);
        if (stopBtnRect && stopBtnVisible) {
            m_shm->stopBtnLeft.store(static_cast<int32_t>(stopBtnRect->left), std::memory_order_relaxed);
            m_shm->stopBtnTop.store(static_cast<int32_t>(stopBtnRect->top), std::memory_order_relaxed);
            m_shm->stopBtnRight.store(static_cast<int32_t>(stopBtnRect->right), std::memory_order_relaxed);
            m_shm->stopBtnBottom.store(static_cast<int32_t>(stopBtnRect->bottom), std::memory_order_relaxed);
            flags |= UIAIH_FLAG_STOP_BTN_VISIBLE;
        } else {
            flags &= ~static_cast<uint32_t>(UIAIH_FLAG_STOP_BTN_VISIBLE);
        }
        m_shm->stateFlags.store(flags, std::memory_order_release);
    }

    void bump_reset_epoch() {
        if (!m_shm) return;
        m_shm->resetEpoch.fetch_add(1, std::memory_order_acq_rel);
    }

    bool pop_event(UiAccessInputEvent& outEv) {
        if (!m_shm) return false;
        return m_shm->try_pop(outEv);
    }

    HANDLE data_event() const { return m_hData; }
    HANDLE exited_event() const { return m_hExited; }
    bool is_active() const { return m_active.load(std::memory_order_acquire); }

    void stop() {
        const bool wasActive = m_active.exchange(false, std::memory_order_acq_rel);
        if (m_shm) {
            m_shm->stateFlags.store(0, std::memory_order_release);
        }
        if (m_hStop) {
            SetEvent(m_hStop);
            if (wasActive && m_hExited) {
                WaitForSingleObject(m_hExited, 400);
            }
        }
        if (m_shm) {
            UnmapViewOfFile(m_shm);
            m_shm = nullptr;
        }
        if (m_hShm) { CloseHandle(m_hShm); m_hShm = nullptr; }
        if (m_hData) { CloseHandle(m_hData); m_hData = nullptr; }
        if (m_hExited) { CloseHandle(m_hExited); m_hExited = nullptr; }
        if (m_hStop) { CloseHandle(m_hStop); m_hStop = nullptr; }
        if (m_hReady) { CloseHandle(m_hReady); m_hReady = nullptr; }
    }

private:
    std::atomic<bool> m_active{ false };
    HANDLE m_hShm = nullptr;
    UiAccessInputHookShm* m_shm = nullptr;
    HANDLE m_hReady = nullptr;
    HANDLE m_hStop = nullptr;
    HANDLE m_hExited = nullptr;
    HANDLE m_hData = nullptr;
};

} // namespace desk2xr
