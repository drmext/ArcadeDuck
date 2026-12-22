// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-FileCopyrightText: 2026 StillJC
// SPDX-License-Identifier: GPL-3.0-only
//
// Modified for ArcadeDuck by StillJC, 2026.

#pragma once
#include "common/windows_headers.h"
#include "input_source.h"
#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <future>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class SettingsInterface;

class Win32RawInputSource final : public InputSource
{
public:
  Win32RawInputSource();
  ~Win32RawInputSource();

  bool Initialize(SettingsInterface& si, std::unique_lock<std::mutex>& settings_lock) override;
  void UpdateSettings(SettingsInterface& si, std::unique_lock<std::mutex>& settings_lock) override;
  bool ReloadDevices() override;
  void Shutdown() override;

  void PollEvents() override;
  std::vector<std::pair<std::string, std::string>> EnumerateDevices() override;
  std::vector<PointerDeviceInfo> EnumeratePointerDevices() override;
  bool SetPointerAbsolutePosition(std::string_view device, float x, float y) override;
  std::vector<InputBindingKey> EnumerateMotors() override;
  bool GetGenericBindingMapping(std::string_view device, GenericInputBindingMapping* mapping) override;
  void UpdateMotorState(InputBindingKey key, float intensity) override;
  void UpdateMotorState(InputBindingKey large_key, InputBindingKey small_key, float large_intensity,
                        float small_intensity) override;

  std::optional<InputBindingKey> ParseKeyString(std::string_view device, std::string_view binding) override;
  TinyString ConvertKeyToString(InputBindingKey key) override;
  TinyString ConvertKeyToIcon(InputBindingKey key) override;

private:
  struct MouseState
  {
    HANDLE device;
    std::string identifier;
    std::string display_name;
    u32 raw_mouse_slot;
    u32 button_device_index = 0;
    u32 button_state;
    s32 last_x;
    s32 last_y;
  };

  struct QueuedRawInput
  {
    u64 timestamp;
    RAWINPUT input;
  };

  static bool RegisterDummyClass();
  static LRESULT CALLBACK DummyWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

  static std::vector<MouseState> EnumerateRawInputMice();
  static std::string GetMouseDeviceName(std::string_view device_path);

  bool StartInputThread();
  void StopInputThread();
  void InputThreadMain(std::promise<bool>* ready);
  bool CreateDummyWindow();
  void DestroyDummyWindow();
  bool SetRawInputCaptureEnabled(bool enabled);
  bool SetRawKeyboardCaptureEnabled(bool enabled);
  std::optional<u32> GetButtonDeviceIndex(std::string_view identifier);
  std::string GetButtonDeviceName(u32 index) const;
  bool OpenDevices();
  void CloseDevices();

  void QueueRawInput(const RAWINPUT* event);
  bool ProcessRawInputEvent(const RAWINPUT* event);
  bool ProcessRawKeyboardEvent(const RAWKEYBOARD& keyboard);

  HWND m_dummy_window = {};
  bool m_raw_input_capture_enabled = false;
  std::atomic<bool> m_raw_keyboard_capture_enabled{false};
  bool m_raw_keyboard_wanted = false;
  std::atomic<bool> m_device_reload_pending{false};
  std::atomic<bool> m_input_thread_stop{false};
  std::atomic<DWORD> m_input_thread_id{0};
  std::thread m_input_thread;
  std::mutex m_queue_mutex;
  std::vector<QueuedRawInput> m_queued_input;
  std::unordered_set<u32> m_raw_keys_down;

  // Retain disconnected identities so their bindings cannot move to another mouse.
  std::vector<std::string> m_button_devices;
  std::vector<MouseState> m_mice;
  std::unordered_map<HANDLE, u32> m_handle_to_mouse_index;
};
