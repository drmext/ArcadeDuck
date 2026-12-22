// SPDX-FileCopyrightText: 2026 StillJC
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "input_source.h"

#include <array>
#include <mutex>
#include <vector>

class SettingsInterface;

class SMXInputSource final : public InputSource
{
public:
  static constexpr u32 NUM_PADS = 2;
  static constexpr u32 NUM_PANELS = 9;

  SMXInputSource();
  ~SMXInputSource();

  bool Initialize(SettingsInterface& si, std::unique_lock<std::mutex>& settings_lock) override;
  void UpdateSettings(SettingsInterface& si, std::unique_lock<std::mutex>& settings_lock) override;
  bool ReloadDevices() override;
  void Shutdown() override;

  void PollEvents() override;
  std::vector<std::pair<std::string, std::string>> EnumerateDevices() override;
  std::vector<InputBindingKey> EnumerateMotors() override;
  bool GetGenericBindingMapping(std::string_view device, GenericInputBindingMapping* mapping) override;
  void UpdateMotorState(InputBindingKey key, float intensity) override;

  std::optional<InputBindingKey> ParseKeyString(std::string_view device, std::string_view binding) override;
  TinyString ConvertKeyToString(InputBindingKey key) override;
  TinyString ConvertKeyToIcon(InputBindingKey key) override;

  // player_lamps[player][0..3] is up, left, right, down.
  void UpdateDDRLights(const bool player_lamps[2][4]);
  void ReleaseGameLights();
  bool LightsEnabled() const { return m_lights_enabled; }

private:
  struct QueuedPadState
  {
    u32 pad;
    u16 mask;
    u64 timestamp;
  };

  struct PadState
  {
    bool connected = false;
    u16 mask = 0;
    char serial[33] = {};
  };

  static void UpdateCallback(int pad, int reason, void* user);
  static void LogCallback(const char* log);

  void QueuePadState(u32 pad, u16 mask, u64 timestamp);
  void ApplyPadMask(u32 pad, u16 mask, u64 timestamp);
  void RefreshPadInfo(u32 pad);
  InputBindingKey MakePanelKey(u32 pad, u32 panel) const;

  std::mutex m_queue_mutex;
  std::vector<QueuedPadState> m_queue;
  std::array<PadState, NUM_PADS> m_pads = {};
  bool m_lights_enabled = true;
  bool m_lights_active = false;
  u8 m_last_lamps = 0;
  u8 m_last_connected = 0;
  u64 m_last_light_send = 0;
};
