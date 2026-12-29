#pragma once
#include <windows.h>
#include <array>

enum class KeyAction { None, Open, Cycle, CycleReverse, Commit, Confirm, Dismiss, NativeRoute };
struct KeyDecision { bool consume{}; KeyAction action{KeyAction::None}; bool maskStart{}; bool beginNativeRoute{}; };

// Mirrors Windows native DevicesFlowUI.dll shortcut semantics:
// - Live hook mode queries modifier state on demand instead of accumulating long-lived
//   Ctrl/Alt/Shift flags that can desynchronize across UIPI or secure desktops.
// - Supports Win+P (+1), Win+Shift+P (-1), hardware projection keys (Win+Ctrl+Shift+F21, F22),
//   bare P / Shift+P cycling while the custom menu is open, and hook-level menu navigation/dismissal.
class KeyboardRouter {
public:
    using KeyStateFn = SHORT(WINAPI*)(int);
    void SetKeyStateQuery(KeyStateFn query) { keyState_ = query ? query : &GetAsyncKeyState; }

    void Mode(bool custom, bool native) {
        custom_ = custom;
        native_ = native;
        session_ = false;
        cycled_ = false;
        ResetKeys();
    }

    void ResetKeys() {
        leftWin_ = false;
        rightWin_ = false;
        ctrl_ = alt_ = shift_ = 0;
        pDown_ = false;
        nativeGesture_ = false;
        winMasked_ = false;
        lastWinDownTick_ = 0;
        consumed_.fill(false);
    }

    void Synchronize() {
        leftWin_ = IsDown(VK_LWIN);
        rightWin_ = IsDown(VK_RWIN);
        ctrl_ = (IsDown(VK_LCONTROL) ? 2u : 0u) | (IsDown(VK_RCONTROL) ? 4u : 0u);
        alt_ = (IsDown(VK_LMENU) ? 2u : 0u) | (IsDown(VK_RMENU) ? 4u : 0u);
        shift_ = (IsDown(VK_LSHIFT) ? 2u : 0u) | (IsDown(VK_RSHIFT) ? 4u : 0u);
        pDown_ = IsDown('P');
        winMasked_ = false;
        lastWinDownTick_ = (leftWin_ || rightWin_) ? GetTickCount64() : 0;
        consumed_.fill(false);
    }

    void ReconcileWinState() {
        if (leftWin_ && !IsDown(VK_LWIN)) leftWin_ = false;
        if (rightWin_ && !IsDown(VK_RWIN)) rightWin_ = false;
        ExpireStaleWin();
        if (!leftWin_ && !rightWin_) ClearWinGesture();
        ReconcileModifier(ctrl_, VK_CONTROL, VK_LCONTROL, VK_RCONTROL);
        ReconcileModifier(alt_, VK_MENU, VK_LMENU, VK_RMENU);
        ReconcileModifier(shift_, VK_SHIFT, VK_LSHIFT, VK_RSHIFT);
        if (pDown_ && !IsConsumed('P') && !IsDown('P')) pDown_ = false;
    }

    bool WinHeld() const { return leftWin_ || rightWin_; }
    void CancelNativeGesture() { nativeGesture_ = false; }
    void MenuOpened() { session_ = true; }
    void MenuClosed() { session_ = false; cycled_ = false; }

    // Resets chord state when a menu is explicitly cancelled (e.g. Escape/close button)
    // while keeping consumed_ intact so the physical key's pending WM_KEYUP is still swallowed.
    void DismissMenu() {
        session_ = false;
        cycled_ = false;
        leftWin_ = false;
        rightWin_ = false;
        pDown_ = false;
        ClearWinGesture();
    }

    static bool IsModifierOrProjectionKey(DWORD vk) {
        return vk == 'P' || vk == VK_LWIN || vk == VK_RWIN ||
               vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
               vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
               vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
               vk == VK_F21 || vk == VK_F22;
    }

    // Production hook entry point: stateless live query for Ctrl/Alt/Shift (matching
    // DevicesFlowUI.dll), paired with a fresh physical Win-press token to reject dirty
    // post-lock GetAsyncKeyState bits.
    KeyDecision FeedLive(DWORD vk, bool down) {
        if (vk == VK_LWIN || vk == VK_RWIN)
            return HandleWinKey(vk, down, IsDown(vk == VK_LWIN ? VK_RWIN : VK_LWIN));
        if (!down)
            return HandleKeyUp(vk);
        if (leftWin_ && !IsDown(VK_LWIN)) leftWin_ = false;
        if (rightWin_ && !IsDown(VK_RWIN)) rightWin_ = false;
        ExpireStaleWin();
        if (!leftWin_ && !rightWin_) ClearWinGesture();
        if (pDown_ && !IsConsumed('P') && !IsConsumed(VK_F21) && !IsConsumed(VK_F22) &&
            !IsDown('P') && !IsDown(VK_F21) && !IsDown(VK_F22)) {
            pDown_ = false;
        }
        const bool winHeld = (leftWin_ || rightWin_);
        if (!session_ && !winHeld && vk != 'P' && vk != VK_F21 && vk != VK_F22)
            return {};
        const bool ctrlHeld = IsDown(VK_CONTROL) || IsDown(VK_LCONTROL) || IsDown(VK_RCONTROL);
        const bool altHeld = IsDown(VK_MENU) || IsDown(VK_LMENU) || IsDown(VK_RMENU);
        const bool shiftHeld = IsDown(VK_SHIFT) || IsDown(VK_LSHIFT) || IsDown(VK_RSHIFT);
        return DecideKeyDown(vk, winHeld, ctrlHeld, altHeld, shiftHeld);
    }

    // Deterministic synthetic entry point for unit/self-tests.
    KeyDecision Feed(DWORD vk, bool down) {
        if (vk == VK_LWIN || vk == VK_RWIN) {
            const bool otherHeld = vk == VK_LWIN ? rightWin_ : leftWin_;
            return HandleWinKey(vk, down, otherHeld);
        }
        if (Modifier(ctrl_, vk, VK_CONTROL, VK_LCONTROL, VK_RCONTROL, down) ||
            Modifier(alt_, vk, VK_MENU, VK_LMENU, VK_RMENU, down) ||
            Modifier(shift_, vk, VK_SHIFT, VK_LSHIFT, VK_RSHIFT, down)) {
            return {};
        }
        if (!down)
            return HandleKeyUp(vk);
        return DecideKeyDown(vk, leftWin_ || rightWin_, ctrl_ != 0, alt_ != 0, shift_ != 0);
    }

private:
    bool IsDown(int vk) const { return (keyState_(vk) & 0x8000) != 0; }
    bool IsConsumed(DWORD vk) const { return vk < consumed_.size() && consumed_[vk]; }
    void MarkConsumed(DWORD vk) { if (vk < consumed_.size()) consumed_[vk] = true; }

    void ClearWinGesture() {
        nativeGesture_ = false;
        winMasked_ = false;
        lastWinDownTick_ = 0;
    }

    void ExpireStaleWin() {
        if ((leftWin_ || rightWin_) && lastWinDownTick_ &&
            GetTickCount64() - lastWinDownTick_ > 15000 && !session_) {
            leftWin_ = false;
            rightWin_ = false;
        }
    }

    KeyDecision HandleWinKey(DWORD vk, bool down, bool otherWinHeld) {
        bool& pressed = vk == VK_LWIN ? leftWin_ : rightWin_;
        pressed = down;
        if (down) {
            lastWinDownTick_ = GetTickCount64();
            return {};
        }
        if (!otherWinHeld) {
            leftWin_ = false;
            rightWin_ = false;
            ClearWinGesture();
            if (session_ && cycled_) {
                cycled_ = false;
                return {false, KeyAction::Commit, false};
            }
        }
        return {};
    }

    KeyDecision HandleKeyUp(DWORD vk) {
        if (vk == 'P' || vk == VK_F21 || vk == VK_F22)
            pDown_ = false;
        if (vk < consumed_.size() && consumed_[vk]) {
            consumed_[vk] = false;
            return {true};
        }
        return {};
    }

    KeyDecision DecideKeyDown(DWORD vk, bool winHeld, bool ctrlHeld, bool altHeld, bool shiftHeld) {
        const bool standardWinP = (vk == 'P' || vk == VK_F22) && winHeld && !ctrlHeld && !altHeld;
        const bool openMenuBareP = (vk == 'P' || vk == VK_F22) && custom_ && session_ && !winHeld && !ctrlHeld && !altHeld;
        const bool hardwareProjectKey = vk == VK_F21 && winHeld && ctrlHeld && shiftHeld && !altHeld;

        if (standardWinP || openMenuBareP || hardwareProjectKey) {
            if (pDown_)
                return {IsConsumed(vk)};
            pDown_ = true;
            if (native_ && winHeld) {
                const bool begin = !nativeGesture_;
                nativeGesture_ = true;
                return {false, KeyAction::NativeRoute, false, begin};
            }
            if (!custom_)
                return {};
            MarkConsumed(vk);
            const bool mask = winHeld && !winMasked_;
            if (winHeld)
                winMasked_ = true;
            const bool reverse = hardwareProjectKey ? false : shiftHeld;
            if (session_) {
                if (winHeld)
                    cycled_ = true;
                return {true, reverse ? KeyAction::CycleReverse : KeyAction::Cycle, mask};
            }
            session_ = true;
            cycled_ = false;
            return {true, KeyAction::Open, mask};
        }

        if (custom_ && session_) {
            if (vk == VK_ESCAPE || (vk == VK_BACK && winHeld && !ctrlHeld && !altHeld)) {
                MarkConsumed(vk);
                session_ = false;
                cycled_ = false;
                return {true, KeyAction::Dismiss, false};
            }
            if (!winHeld && !ctrlHeld && !altHeld) {
                if (vk == VK_LEFT || vk == VK_UP || (vk == VK_TAB && shiftHeld)) {
                    MarkConsumed(vk);
                    return {true, KeyAction::CycleReverse, false};
                }
                if (vk == VK_RIGHT || vk == VK_DOWN || (vk == VK_TAB && !shiftHeld)) {
                    MarkConsumed(vk);
                    return {true, KeyAction::Cycle, false};
                }
                if ((vk == VK_RETURN || vk == VK_SPACE) && !shiftHeld) {
                    MarkConsumed(vk);
                    session_ = false;
                    cycled_ = false;
                    return {true, KeyAction::Confirm, false};
                }
            }
        }
        return {};
    }

    void ReconcileModifier(unsigned& state, int generic, int left, int right) const {
        if (!state) return;
        if ((state & 2u) && !IsDown(left)) state &= ~2u;
        if ((state & 4u) && !IsDown(right)) state &= ~4u;
        if ((state & 1u) && !IsDown(generic) && !(state & 6u)) state &= ~1u;
    }

    static bool Modifier(unsigned& state, DWORD vk, DWORD generic, DWORD left, DWORD right, bool down) {
        unsigned bit = vk == generic ? 1u : vk == left ? 2u : vk == right ? 4u : 0u;
        if (!bit) return false;
        if (down) state |= bit;
        else {
            state &= ~bit;
            if (bit != 1u) state &= ~1u;
            else state = 0u;
        }
        return true;
    }

    bool leftWin_{}, rightWin_{}, pDown_{};
    unsigned ctrl_{}, alt_{}, shift_{};
    bool custom_{}, native_{}, session_{}, cycled_{};
    bool nativeGesture_{}, winMasked_{};
    ULONGLONG lastWinDownTick_{};
    std::array<bool, 256> consumed_{};
    KeyStateFn keyState_ = &GetAsyncKeyState;
};
