// SPDX-FileCopyrightText: 2026 StillJC
// SPDX-License-Identifier: GPL-3.0-only

#include "smx_input_source.h"

#include "common/log.h"
#include "common/string_util.h"
#include "common/timer.h"
#include "core/settings.h"
#include "input_manager.h"

#include "SMX.h"

#include <cstring>

#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")

Log_SetChannel(SMXInputSource);

static constexpr const char* s_panel_names[SMXInputSource::NUM_PANELS] = {
  "UpLeft", "Up", "UpRight", "Left", "Center", "Right", "DownLeft", "Down", "DownRight"};

static SMXInputSource* s_smx_source = nullptr;

SMXInputSource::SMXInputSource() = default;

SMXInputSource::~SMXInputSource()
{
  if (s_smx_source == this)
    Shutdown();
}

bool SMXInputSource::Initialize(SettingsInterface& si, std::unique_lock<std::mutex>& settings_lock)
{
  (void)settings_lock;

  m_lights_enabled = si.GetBoolValue("InputSources", "SMXLights", true);
  s_smx_source = this;
  SMX_SetLogCallback(&SMXInputSource::LogCallback);
  SMX_Start([](int pad, SMXUpdateCallbackReason reason, void* user) { UpdateCallback(pad, static_cast<int>(reason), user); },
            this);
  INFO_LOG("StepManiaX SDK started ({})", SMX_Version());
  return true;
}

void SMXInputSource::UpdateSettings(SettingsInterface& si, std::unique_lock<std::mutex>& settings_lock)
{
  (void)settings_lock;
  m_lights_enabled = si.GetBoolValue("InputSources", "SMXLights", true);
}

bool SMXInputSource::ReloadDevices()
{
  bool changed = false;
  for (u32 pad = 0; pad < NUM_PADS; pad++)
  {
    const bool was_connected = m_pads[pad].connected;
    RefreshPadInfo(pad);
    changed |= (was_connected != m_pads[pad].connected);
  }
  return changed;
}

void SMXInputSource::Shutdown()
{
  if (s_smx_source != this)
    return;

  ReleaseGameLights();
  SMX_Stop();
  s_smx_source = nullptr;

  std::lock_guard lock(m_queue_mutex);
  m_queue.clear();
  m_pads = {};
}

void SMXInputSource::PollEvents()
{
  std::vector<QueuedPadState> queued;
  {
    std::lock_guard lock(m_queue_mutex);
    queued.swap(m_queue);
  }

  for (const QueuedPadState& event : queued)
  {
    if (event.pad >= NUM_PADS)
      continue;

    RefreshPadInfo(event.pad);
    ApplyPadMask(event.pad, m_pads[event.pad].connected ? event.mask : 0, event.timestamp);
  }

  InputManager::SetRawEventTimestamp(0);

  for (u32 pad = 0; pad < NUM_PADS; pad++)
    RefreshPadInfo(pad);
}

std::vector<std::pair<std::string, std::string>> SMXInputSource::EnumerateDevices()
{
  std::vector<std::pair<std::string, std::string>> ret;
  for (u32 pad = 0; pad < NUM_PADS; pad++)
  {
    RefreshPadInfo(pad);
    if (!m_pads[pad].connected)
      continue;

    std::string name = fmt::format("StepManiaX Pad {}", pad);
    if (m_pads[pad].serial[0] != '\0')
      name = fmt::format("{} ({})", name, m_pads[pad].serial);
    ret.emplace_back(fmt::format("SMX-{}", pad), std::move(name));
  }
  return ret;
}

std::vector<InputBindingKey> SMXInputSource::EnumerateMotors()
{
  return {};
}

bool SMXInputSource::GetGenericBindingMapping(std::string_view device, GenericInputBindingMapping* mapping)
{
  (void)device;
  (void)mapping;
  return false;
}

void SMXInputSource::UpdateMotorState(InputBindingKey key, float intensity)
{
  (void)key;
  (void)intensity;
}

std::optional<InputBindingKey> SMXInputSource::ParseKeyString(std::string_view device, std::string_view binding)
{
  if (!device.starts_with("SMX-") || binding.empty())
    return std::nullopt;

  const std::optional<s32> pad = StringUtil::FromChars<s32>(device.substr(4));
  if (!pad.has_value() || pad.value() < 0 || pad.value() >= static_cast<s32>(NUM_PADS))
    return std::nullopt;

  if (!binding.starts_with("Panel"))
    return std::nullopt;

  const std::optional<s32> panel = StringUtil::FromChars<s32>(binding.substr(5));
  if (!panel.has_value() || panel.value() < 0 || panel.value() >= static_cast<s32>(NUM_PANELS))
    return std::nullopt;

  return MakePanelKey(static_cast<u32>(pad.value()), static_cast<u32>(panel.value()));
}

TinyString SMXInputSource::ConvertKeyToString(InputBindingKey key)
{
  TinyString ret;
  if (key.source_type == InputSourceType::SMX && key.source_subtype == InputSubclass::ControllerButton &&
      key.data < NUM_PANELS)
  {
    ret.format("SMX-{}/Panel{}", static_cast<u32>(key.source_index), key.data);
  }
  return ret;
}

TinyString SMXInputSource::ConvertKeyToIcon(InputBindingKey key)
{
  TinyString ret;
  if (key.source_type == InputSourceType::SMX && key.source_subtype == InputSubclass::ControllerButton &&
      key.data < NUM_PANELS)
  {
    ret.format("SMX-{} {}", static_cast<u32>(key.source_index), s_panel_names[key.data]);
  }
  return ret;
}

void SMXInputSource::UpdateCallback(int pad, int reason, void* user)
{
  (void)reason;
  SMXInputSource* source = static_cast<SMXInputSource*>(user);
  if (!source || pad < 0 || pad >= static_cast<int>(NUM_PADS))
    return;

  source->QueuePadState(static_cast<u32>(pad), SMX_GetInputState(pad), Common::Timer::GetCurrentValue());
}

void SMXInputSource::LogCallback(const char* log)
{
  if (log)
    INFO_LOG("{}", log);
}

void SMXInputSource::QueuePadState(u32 pad, u16 mask, u64 timestamp)
{
  std::lock_guard lock(m_queue_mutex);
  if (m_queue.size() >= 256)
    m_queue.erase(m_queue.begin());
  m_queue.push_back({pad, mask, timestamp});
}

void SMXInputSource::ApplyPadMask(u32 pad, u16 mask, u64 timestamp)
{
  const u16 changed = static_cast<u16>(m_pads[pad].mask ^ mask);
  if (changed == 0)
    return;

  InputManager::SetRawEventTimestamp(timestamp);
  for (u32 panel = 0; panel < NUM_PANELS; panel++)
  {
    const u16 bit = static_cast<u16>(1u << panel);
    if ((changed & bit) == 0)
      continue;

    InputManager::InvokeEvents(MakePanelKey(pad, panel), (mask & bit) ? 1.0f : 0.0f);
  }
  m_pads[pad].mask = mask;
}

void SMXInputSource::RefreshPadInfo(u32 pad)
{
  SMXInfo info = {};
  SMX_GetInfo(static_cast<int>(pad), &info);
  const bool was_connected = m_pads[pad].connected;
  m_pads[pad].connected = info.m_bConnected;
  if (info.m_bConnected)
  {
    std::memcpy(m_pads[pad].serial, info.m_Serial, sizeof(m_pads[pad].serial));
    if (!was_connected)
    {
      std::string name = fmt::format("StepManiaX Pad {}", pad);
      if (m_pads[pad].serial[0] != '\0')
        name = fmt::format("{} ({})", name, m_pads[pad].serial);
      InputManager::OnInputDeviceConnected(fmt::format("SMX-{}", pad), name);
    }
  }
  else
  {
    m_pads[pad].serial[0] = '\0';
    if (m_pads[pad].mask != 0)
      ApplyPadMask(pad, 0, Common::Timer::GetCurrentValue());
    if (was_connected)
    {
      InputBindingKey key = MakePanelKey(pad, 0);
      InputManager::OnInputDeviceDisconnected(key, fmt::format("SMX-{}", pad));
    }
  }
}

InputBindingKey SMXInputSource::MakePanelKey(u32 pad, u32 panel) const
{
  return InputSource::MakeGenericControllerButtonKey(InputSourceType::SMX, pad, static_cast<s32>(panel));
}

void SMXInputSource::UpdateDDRLights(const bool player_lamps[2][4])
{
  static constexpr u32 LIGHT_BYTES = NUM_PADS * NUM_PANELS * 25 * 3;
  static constexpr u32 PANEL_FOR_LAMP[4] = {1, 3, 5, 7}; // up, left, right, down
  static constexpr u8 LAMP_RGB[4][3] = {{234, 33, 117}, {23, 168, 226}, {23, 168, 226}, {234, 33, 117}};

  u8 connected = 0;
  u32 connected_count = 0;
  u32 sole_pad = 0;
  for (u32 pad = 0; pad < NUM_PADS; pad++)
  {
    if (!m_pads[pad].connected)
      continue;
    connected |= static_cast<u8>(1u << pad);
    sole_pad = pad;
    connected_count++;
  }

  // No pad to light. Remember the disconnect so a later connect resends at once.
  if (connected_count == 0)
  {
    m_last_connected = 0;
    return;
  }

  u8 lamps = 0;
  for (u32 player = 0; player < 2; player++)
  {
    for (u32 lamp = 0; lamp < 4; lamp++)
    {
      if (player_lamps[player][lamp])
        lamps |= static_cast<u8>(1u << (player * 4 + lamp));
    }
  }

  const u64 now = Common::Timer::GetCurrentValue();
  const bool changed = !m_lights_active || lamps != m_last_lamps || connected != m_last_connected;
  // Pads restore auto-lights after ~1 s with no update. 500 ms holds game lighting without 30 Hz USB traffic.
  if (!changed && Common::Timer::ConvertValueToMilliseconds(now - m_last_light_send) < 500.0)
    return;

  char data[LIGHT_BYTES] = {};
  for (u32 pad = 0; pad < NUM_PADS; pad++)
  {
    if ((connected & (1u << pad)) == 0)
      continue;

    const u32 player = (connected_count == 1 && pad == sole_pad) ? 0 : pad;
    for (u32 lamp = 0; lamp < 4; lamp++)
    {
      if (!player_lamps[player][lamp])
        continue;

      char* leds = data + ((pad * NUM_PANELS + PANEL_FOR_LAMP[lamp]) * 25 * 3);
      for (u32 led = 0; led < 25; led++)
      {
        leds[led * 3 + 0] = static_cast<char>(LAMP_RGB[lamp][0]);
        leds[led * 3 + 1] = static_cast<char>(LAMP_RGB[lamp][1]);
        leds[led * 3 + 2] = static_cast<char>(LAMP_RGB[lamp][2]);
      }
    }
  }

  SMX_SetLights2(data, static_cast<int>(LIGHT_BYTES));
  m_lights_active = true;
  m_last_lamps = lamps;
  m_last_connected = connected;
  m_last_light_send = now;
}

void SMXInputSource::ReleaseGameLights()
{
  if (!m_lights_active)
    return;

  SMX_ReenableAutoLights();
  m_lights_active = false;
  m_last_lamps = 0;
  m_last_connected = 0;
  m_last_light_send = 0;
}

std::unique_ptr<InputSource> InputSource::CreateSMXSource()
{
  return std::make_unique<SMXInputSource>();
}
