// SPDX-FileCopyrightText: 2026 Batocera
// SPDX-License-Identifier: GPL-3.0-only

// Linux counterpart of Win32RawInputSource: one evdev node per mouse or lightgun.

#include "evdev_raw_input_source.h"

#include "common/log.h"
#include "common/string_util.h"
#include "common/threading.h"
#include "common/timer.h"
#include "core/fullscreen_ui.h"
#include "input_manager.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <libudev.h>
#include <linux/input.h>
#include <map>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <utility>

Log_SetChannel(EvdevRawInputSource);

// The five mouse buttons first, matching Win32 Raw Input, then the numbered buttons lightguns use.
static constexpr u32 NUM_BUTTONS = 13;
static constexpr std::array<u16, NUM_BUTTONS> BUTTON_CODES = {{BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA,
                                                               BTN_1, BTN_2, BTN_3, BTN_4, BTN_5, BTN_6, BTN_7, BTN_8}};

static InputBindingKey MakeRawMouseButtonKey(u32 slot, u32 button)
{
  InputBindingKey key = {};
  key.source_type = InputSourceType::RawInput;
  key.source_subtype = InputSubclass::ControllerButton;
  key.source_index = slot;
  key.data = button;
  return key;
}

template<size_t N>
static bool TestBit(const std::array<unsigned long, N>& bits, u32 bit)
{
  constexpr u32 bits_per_long = sizeof(unsigned long) * 8;
  return (bits[bit / bits_per_long] >> (bit % bits_per_long)) & 1;
}

EvdevRawInputSource::EvdevRawInputSource() = default;

EvdevRawInputSource::~EvdevRawInputSource()
{
  Shutdown();
}

bool EvdevRawInputSource::Initialize(SettingsInterface& si, std::unique_lock<std::mutex>& settings_lock)
{
  m_udev = udev_new();
  if (!m_udev)
  {
    ERROR_LOG("udev_new() failed");
    return false;
  }

  m_monitor = udev_monitor_new_from_netlink(m_udev, "udev");
  if (m_monitor)
  {
    udev_monitor_filter_add_match_subsystem_devtype(m_monitor, "input", nullptr);
    if (udev_monitor_enable_receiving(m_monitor) < 0)
    {
      udev_monitor_unref(m_monitor);
      m_monitor = nullptr;
    }
  }
  if (!m_monitor)
    WARNING_LOG("Failed to create udev monitor, hotplug is unavailable");

  if (!OpenDevices())
    return false;

  if (!StartInputThread())
  {
    Shutdown();
    return false;
  }

  return true;
}

void EvdevRawInputSource::UpdateSettings(SettingsInterface& si, std::unique_lock<std::mutex>& settings_lock)
{
}

bool EvdevRawInputSource::ReloadDevices()
{
  std::lock_guard lock(m_device_mutex);
  const bool opened = OpenDevices();
  WakeInputThread();
  return opened;
}

void EvdevRawInputSource::Shutdown()
{
  StopInputThread();
  CloseDevices();

  if (m_monitor)
  {
    udev_monitor_unref(m_monitor);
    m_monitor = nullptr;
  }
  if (m_udev)
  {
    udev_unref(m_udev);
    m_udev = nullptr;
  }
}

void EvdevRawInputSource::PollEvents()
{
  std::lock_guard device_lock(m_device_mutex);
  if (m_device_reload_pending.exchange(false, std::memory_order_acq_rel))
  {
    OpenDevices();
    WakeInputThread();
  }

  std::vector<QueuedEvent> queued;
  {
    std::lock_guard queue_lock(m_queue_mutex);
    queued.swap(m_queued_events);
  }

  for (const QueuedEvent& queued_event : queued)
  {
    const auto it = std::find_if(m_mice.begin(), m_mice.end(), [&queued_event](const MouseState& mouse) {
      return mouse.identifier == queued_event.identifier;
    });
    if (it == m_mice.end())
      continue;

    InputManager::SetRawEventTimestamp(queued_event.timestamp);
    ApplyQueuedEvent(*it, queued_event.event);
  }
  InputManager::SetRawEventTimestamp(0);
}

std::vector<std::pair<std::string, std::string>> EvdevRawInputSource::EnumerateDevices()
{
  std::vector<std::pair<std::string, std::string>> ret;
  for (const MouseState& mouse : m_mice)
    ret.emplace_back(GetButtonDeviceName(mouse.button_device_index), mouse.display_name);

  return ret;
}

std::vector<PointerDeviceInfo> EvdevRawInputSource::EnumeratePointerDevices()
{
  struct udev* udev = m_udev ? udev_ref(m_udev) : udev_new();
  if (!udev)
    return {};

  std::vector<PointerDeviceInfo> ret;
  for (const DeviceInfo& info : EnumerateEvdevMice(udev))
  {
    const int fd = open(info.devnode.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    const bool permission_denied = (fd < 0 && (errno == EACCES || errno == EPERM));
    if (fd >= 0)
      close(fd);

    ret.push_back({info.identifier, info.display_name, "Linux evdev pointer", true, permission_denied});
  }

  udev_unref(udev);
  return ret;
}

bool EvdevRawInputSource::SetPointerAbsolutePosition(std::string_view device, float x, float y)
{
  const auto it = std::find_if(m_mice.begin(), m_mice.end(),
                               [device](const MouseState& mouse) { return mouse.identifier == device; });
  if (it == m_mice.end())
    return false;

  InputManager::SetRawPointerVirtualPosition(it->raw_mouse_slot, x, y);
  InputManager::InvokePointerAbsoluteCallbacksLocal(it->identifier, x, y);
  return true;
}

std::vector<InputBindingKey> EvdevRawInputSource::EnumerateMotors()
{
  return {};
}

bool EvdevRawInputSource::GetGenericBindingMapping(std::string_view device, GenericInputBindingMapping* mapping)
{
  return false;
}

void EvdevRawInputSource::UpdateMotorState(InputBindingKey key, float intensity)
{
}

void EvdevRawInputSource::UpdateMotorState(InputBindingKey large_key, InputBindingKey small_key, float large_intensity,
                                           float small_intensity)
{
}

std::optional<u32> EvdevRawInputSource::GetButtonDeviceIndex(std::string_view identifier)
{
  const auto it = std::find(m_button_devices.begin(), m_button_devices.end(), identifier);
  if (it != m_button_devices.end())
    return static_cast<u32>(it - m_button_devices.begin());

  // InputBindingKey reserves eight bits for the device index.
  if (m_button_devices.size() >= 256)
  {
    ERROR_LOG("Too many raw input button device identities");
    return std::nullopt;
  }
  const u32 index = static_cast<u32>(m_button_devices.size());
  m_button_devices.emplace_back(identifier);
  return index;
}

std::string EvdevRawInputSource::GetButtonDeviceName(u32 index) const
{
  if (index >= m_button_devices.size())
    return {};

  // Hex encoding keeps device paths clear of binding '/' and chord '&' separators.
  static constexpr char digits[] = "0123456789abcdef";
  std::string name = "RawInput-";
  for (const unsigned char byte : m_button_devices[index])
  {
    name.push_back(digits[byte >> 4]);
    name.push_back(digits[byte & 15]);
  }
  return name;
}

std::optional<InputBindingKey> EvdevRawInputSource::ParseKeyString(std::string_view device, std::string_view binding)
{
  if (!binding.starts_with("Button"))
    return std::nullopt;
  const std::optional<u32> button = StringUtil::FromChars<u32>(binding.substr(6));
  if (!button.has_value() || button.value() >= NUM_BUTTONS)
    return std::nullopt;

  std::optional<u32> index;
  if (device.starts_with("RawInput-"))
  {
    const std::string_view encoded = device.substr(9);
    if (encoded.empty() || (encoded.size() & 1) != 0 || encoded.size() > 65536)
      return std::nullopt;
    const auto hex_digit = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    std::string identifier;
    identifier.reserve(encoded.size() / 2);
    for (size_t i = 0; i < encoded.size(); i += 2)
    {
      const int high = hex_digit(encoded[i]);
      const int low = hex_digit(encoded[i + 1]);
      if (high < 0 || low < 0 || (high == 0 && low == 0))
        return std::nullopt;
      identifier.push_back(static_cast<char>((high << 4) | low));
    }
    if (!identifier.starts_with("RawInput:"))
      return std::nullopt;
    index = GetButtonDeviceIndex(identifier);
  }
  else if (device.starts_with("RawMouse-"))
  {
    const std::optional<u32> slot = StringUtil::FromChars<u32>(device.substr(9));
    if (!slot.has_value())
      return std::nullopt;
    const auto it = std::find_if(m_mice.begin(), m_mice.end(), [slot](const MouseState& mouse) {
      return mouse.raw_mouse_slot == slot.value();
    });
    if (it != m_mice.end())
      index = it->button_device_index;
  }
  if (!index.has_value())
    return std::nullopt;
  return MakeRawMouseButtonKey(index.value(), button.value());
}

TinyString EvdevRawInputSource::ConvertKeyToString(InputBindingKey key)
{
  TinyString ret;
  if (key.source_type == InputSourceType::RawInput && key.source_subtype == InputSubclass::ControllerButton &&
      key.source_index < m_button_devices.size() && key.data < NUM_BUTTONS)
  {
    ret.format("{}/Button{}", GetButtonDeviceName(key.source_index), key.data);
  }
  return ret;
}

TinyString EvdevRawInputSource::ConvertKeyToIcon(InputBindingKey key)
{
  TinyString ret;
  if (key.source_type != InputSourceType::RawInput || key.source_subtype != InputSubclass::ControllerButton ||
      key.source_index >= m_button_devices.size() || key.data >= NUM_BUTTONS)
    return ret;
  const auto it = std::find_if(m_mice.begin(), m_mice.end(), [key](const MouseState& mouse) {
    return mouse.button_device_index == key.source_index;
  });
  ret.format("Button {} - {}", key.data + 1,
             it != m_mice.end() ? it->display_name.c_str() : "Disconnected raw input device");
  return ret;
}

std::vector<EvdevRawInputSource::DeviceInfo> EvdevRawInputSource::EnumerateEvdevMice(struct udev* udev)
{
  std::vector<DeviceInfo> mice;
  struct udev_enumerate* enumerate = udev_enumerate_new(udev);
  if (!enumerate)
    return mice;

  // Property matches are OR'ed: lightguns are not always tagged as mice.
  udev_enumerate_add_match_subsystem(enumerate, "input");
  udev_enumerate_add_match_property(enumerate, "ID_INPUT_MOUSE", "1");
  udev_enumerate_add_match_property(enumerate, "ID_INPUT_GUN", "1");
  udev_enumerate_scan_devices(enumerate);

  struct udev_list_entry* entry;
  udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(enumerate))
  {
    struct udev_device* dev = udev_device_new_from_syspath(udev, udev_list_entry_get_name(entry));
    if (!dev)
      continue;

    const char* devnode = udev_device_get_devnode(dev);
    if (devnode && std::string_view(devnode).starts_with("/dev/input/event"))
    {
      struct udev_device* parent = udev_device_get_parent(dev);
      const char* name = parent ? udev_device_get_sysattr_value(parent, "name") : nullptr;
      const char* vid = udev_device_get_property_value(dev, "ID_VENDOR_ID");
      const char* pid = udev_device_get_property_value(dev, "ID_MODEL_ID");
      std::string display_name = (name && *name) ? std::string(name) : std::string("Linux evdev mouse");
      if (vid && pid)
        display_name = fmt::format("{} [{}:{}]", display_name, vid, pid);

      mice.push_back({fmt::format("RawInput:{}", devnode), devnode, std::move(display_name)});
    }

    udev_device_unref(dev);
  }
  udev_enumerate_unref(enumerate);

  std::sort(mice.begin(), mice.end(),
            [](const DeviceInfo& lhs, const DeviceInfo& rhs) { return lhs.identifier < rhs.identifier; });

  std::map<std::string, u32> name_counts;
  for (const DeviceInfo& mouse : mice)
    ++name_counts[mouse.display_name];

  std::map<std::string, u32> name_ordinals;
  for (DeviceInfo& mouse : mice)
  {
    const std::string base_name = mouse.display_name;
    if (name_counts[base_name] > 1)
      mouse.display_name = fmt::format("{} ({})", base_name, ++name_ordinals[base_name]);
  }

  return mice;
}

bool EvdevRawInputSource::OpenMouse(MouseState& mouse, const std::string& devnode)
{
  const int fd = open(devnode.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
  {
    const int error = errno;
    if (error == EACCES || error == EPERM)
      WARNING_LOG("Failed to open {}: permission denied ({}). Check Linux input device permissions.", devnode, error);
    else
      WARNING_LOG("Failed to open {}: {}", devnode, error);
    return false;
  }

  std::array<unsigned long, (ABS_CNT + sizeof(unsigned long) * 8 - 1) / (sizeof(unsigned long) * 8)> abs_bits = {};
  ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits.data());

  struct input_absinfo abs_x = {}, abs_y = {};
  mouse.absolute = TestBit(abs_bits, ABS_X) && TestBit(abs_bits, ABS_Y) &&
                   ioctl(fd, EVIOCGABS(ABS_X), &abs_x) >= 0 && ioctl(fd, EVIOCGABS(ABS_Y), &abs_y) >= 0 &&
                   abs_x.maximum > abs_x.minimum && abs_y.maximum > abs_y.minimum;
  if (mouse.absolute)
  {
    mouse.min_x = abs_x.minimum;
    mouse.max_x = abs_x.maximum;
    mouse.min_y = abs_y.minimum;
    mouse.max_y = abs_y.maximum;
    mouse.abs_x = abs_x.value;
    mouse.abs_y = abs_y.value;
  }

  mouse.fd = fd;
  return true;
}

bool EvdevRawInputSource::OpenDevices()
{
  if (!m_udev)
    return false;

  std::vector<MouseState> mice;
  for (const DeviceInfo& info : EnumerateEvdevMice(m_udev))
  {
    const std::optional<u32> index = GetButtonDeviceIndex(info.identifier);
    if (!index.has_value())
      continue;

    MouseState mouse;
    mouse.identifier = info.identifier;
    mouse.display_name = info.display_name;
    mouse.button_device_index = index.value();

    const auto old_it = std::find_if(m_mice.begin(), m_mice.end(), [&info](const MouseState& old_mouse) {
      return old_mouse.identifier == info.identifier && old_mouse.fd >= 0;
    });
    if (old_it != m_mice.end())
    {
      mouse = *old_it;
      old_it->fd = -1;
      mouse.display_name = info.display_name;
    }
    else if (!OpenMouse(mouse, info.devnode))
    {
      continue;
    }

    mice.push_back(std::move(mouse));
  }

  // Keep the pointer slot of devices that stay connected, give new ones the lowest free slot.
  std::vector<bool> slot_used;
  std::vector<bool> slot_assigned(mice.size(), false);
  for (u32 i = 0; i < static_cast<u32>(mice.size()); i++)
  {
    const bool existing = std::any_of(m_mice.begin(), m_mice.end(), [&mice, i](const MouseState& old_mouse) {
      return old_mouse.identifier == mice[i].identifier;
    });
    if (!existing)
      continue;

    if (slot_used.size() <= mice[i].raw_mouse_slot)
      slot_used.resize(mice[i].raw_mouse_slot + 1, false);
    slot_used[mice[i].raw_mouse_slot] = true;
    slot_assigned[i] = true;
  }
  for (u32 i = 0; i < static_cast<u32>(mice.size()); i++)
  {
    if (slot_assigned[i])
      continue;

    u32 slot = 0;
    while (slot < slot_used.size() && slot_used[slot])
      slot++;
    if (slot == slot_used.size())
      slot_used.push_back(true);
    else
      slot_used[slot] = true;
    mice[i].raw_mouse_slot = slot;
  }

  for (MouseState& old_mouse : m_mice)
  {
    const bool still_present = std::any_of(mice.begin(), mice.end(), [&old_mouse](const MouseState& mouse) {
      return mouse.identifier == old_mouse.identifier;
    });
    if (old_mouse.fd >= 0)
      close(old_mouse.fd);
    if (!still_present)
      InputManager::OnInputDeviceDisconnected(MakeRawMouseButtonKey(old_mouse.button_device_index, 0),
                                              GetButtonDeviceName(old_mouse.button_device_index));
  }
  for (const MouseState& mouse : mice)
  {
    const bool existing = std::any_of(m_mice.begin(), m_mice.end(), [&mouse](const MouseState& old_mouse) {
      return old_mouse.identifier == mouse.identifier;
    });
    if (!existing)
    {
      InputManager::OnInputDeviceConnected(GetButtonDeviceName(mouse.button_device_index), mouse.display_name);
      InputManager::ResetRawPointerVirtualPosition(mouse.raw_mouse_slot);
    }
  }

  m_mice = std::move(mice);
  DEV_LOG("Found {} mice", m_mice.size());
  return true;
}

void EvdevRawInputSource::CloseDevices()
{
  for (MouseState& mouse : m_mice)
  {
    if (mouse.fd >= 0)
      close(mouse.fd);
    InputManager::OnInputDeviceDisconnected(MakeRawMouseButtonKey(mouse.button_device_index, 0),
                                            GetButtonDeviceName(mouse.button_device_index));
  }

  m_mice.clear();
}

bool EvdevRawInputSource::StartInputThread()
{
  m_wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (m_wake_fd < 0)
  {
    ERROR_LOG("eventfd() failed: {}", errno);
    return false;
  }

  m_input_thread_stop.store(false, std::memory_order_release);
  m_input_thread = std::thread(&EvdevRawInputSource::InputThreadMain, this);
  return true;
}

void EvdevRawInputSource::WakeInputThread()
{
  if (m_wake_fd < 0)
    return;

  const uint64_t wake = 1;
  if (write(m_wake_fd, &wake, sizeof(wake)) < 0 && errno != EAGAIN)
    WARNING_LOG("Failed to wake evdev input thread: {}", errno);
}

void EvdevRawInputSource::StopInputThread()
{
  m_input_thread_stop.store(true, std::memory_order_release);
  WakeInputThread();
  if (m_input_thread.joinable())
    m_input_thread.join();
  if (m_wake_fd >= 0)
  {
    close(m_wake_fd);
    m_wake_fd = -1;
  }

  std::lock_guard lock(m_queue_mutex);
  m_queued_events.clear();
}

void EvdevRawInputSource::InputThreadMain()
{
  Threading::SetNameOfCurrentThread("Raw Input");

  while (!m_input_thread_stop.load(std::memory_order_acquire))
  {
    std::vector<pollfd> fds;
    std::vector<std::string> identifiers;
    {
      std::lock_guard lock(m_device_mutex);
      fds.reserve(m_mice.size() + 2);
      identifiers.reserve(m_mice.size());
      for (const MouseState& mouse : m_mice)
      {
        if (mouse.fd < 0)
          continue;
        fds.push_back({mouse.fd, POLLIN, 0});
        identifiers.push_back(mouse.identifier);
      }
    }

    const size_t mouse_count = fds.size();
    if (m_monitor)
      fds.push_back({udev_monitor_get_fd(m_monitor), POLLIN, 0});
    if (m_wake_fd >= 0)
      fds.push_back({m_wake_fd, POLLIN, 0});

    const int ready = poll(fds.data(), static_cast<nfds_t>(fds.size()), -1);
    if (ready < 0)
    {
      if (errno == EINTR)
        continue;
      ERROR_LOG("poll() failed: {}", errno);
      break;
    }

    if (m_wake_fd >= 0 && (fds.back().revents & POLLIN))
    {
      uint64_t wake = 0;
      read(m_wake_fd, &wake, sizeof(wake));
    }

    if (m_monitor)
    {
      const size_t monitor_index = mouse_count;
      if (monitor_index < fds.size() && (fds[monitor_index].revents & POLLIN))
      {
        while (struct udev_device* dev = udev_monitor_receive_device(m_monitor))
        {
          const char* devnode = udev_device_get_devnode(dev);
          if (devnode && std::string_view(devnode).starts_with("/dev/input/event"))
            m_device_reload_pending.store(true, std::memory_order_release);
          udev_device_unref(dev);
        }
      }
    }

    std::lock_guard lock(m_device_mutex);
    for (size_t i = 0; i < mouse_count; i++)
    {
      if ((fds[i].revents & (POLLIN | POLLERR | POLLHUP)) == 0)
        continue;

      const auto it = std::find_if(m_mice.begin(), m_mice.end(), [&identifiers, i](const MouseState& mouse) {
        return mouse.identifier == identifiers[i];
      });
      if (it == m_mice.end() || it->fd < 0)
        continue;

      DrainDeviceEvents(*it);
    }
  }
}

void EvdevRawInputSource::DrainDeviceEvents(MouseState& mouse)
{
  std::array<struct input_event, 64> events;
  for (;;)
  {
    const ssize_t bytes = read(mouse.fd, events.data(), sizeof(events));
    if (bytes < 0)
    {
      if (errno != EAGAIN && errno != EINTR)
        m_device_reload_pending.store(true, std::memory_order_release);
      return;
    }
    if (bytes == 0)
    {
      m_device_reload_pending.store(true, std::memory_order_release);
      return;
    }

    const u64 timestamp = Common::Timer::GetCurrentValue();
    const size_t count = static_cast<size_t>(bytes) / sizeof(struct input_event);
    std::lock_guard lock(m_queue_mutex);
    for (size_t i = 0; i < count; i++)
      m_queued_events.push_back({mouse.identifier, timestamp, events[i]});
  }
}

void EvdevRawInputSource::ApplyQueuedEvent(MouseState& mouse, const struct input_event& ev)
{
  switch (ev.type)
  {
    case EV_ABS:
    {
      if (ev.code == ABS_X)
      {
        mouse.abs_x = ev.value;
        mouse.abs_changed = true;
      }
      else if (ev.code == ABS_Y)
      {
        mouse.abs_y = ev.value;
        mouse.abs_changed = true;
      }
    }
    break;

    case EV_REL:
    {
      if (ev.code == REL_X)
        mouse.rel_x += ev.value;
      else if (ev.code == REL_Y)
        mouse.rel_y += ev.value;
    }
    break;

    case EV_KEY:
    {
      // Autorepeat (value 2) carries no new state.
      if (ev.value > 1)
        break;

      const auto it = std::find(BUTTON_CODES.begin(), BUTTON_CODES.end(), ev.code);
      if (it != BUTTON_CODES.end() && !FullscreenUI::HasActiveWindow())
      {
        InputManager::InvokeEvents(
          MakeRawMouseButtonKey(mouse.button_device_index, static_cast<u32>(it - BUTTON_CODES.begin())),
          static_cast<float>(ev.value), GenericInputBinding::Unknown);
      }
    }
    break;

    case EV_SYN:
    {
      if (ev.code == SYN_REPORT)
        FlushMotion(mouse);
    }
    break;

    default:
      break;
  }
}

void EvdevRawInputSource::FlushMotion(MouseState& mouse)
{
  if (mouse.absolute && mouse.abs_changed)
  {
    mouse.abs_changed = false;
    if (!FullscreenUI::HasActiveWindow())
    {
      const float x = static_cast<float>(mouse.abs_x - mouse.min_x) / static_cast<float>(mouse.max_x - mouse.min_x);
      const float y = static_cast<float>(mouse.abs_y - mouse.min_y) / static_cast<float>(mouse.max_y - mouse.min_y);
      InputManager::InvokePointerAbsoluteCallbacks(mouse.identifier, x, y);
    }
  }

  if (mouse.rel_x != 0 || mouse.rel_y != 0)
  {
    const float dx = static_cast<float>(std::exchange(mouse.rel_x, 0));
    const float dy = static_cast<float>(std::exchange(mouse.rel_y, 0));
    if (FullscreenUI::HasActiveWindow())
      return;
    if (dx != 0.0f)
      InputManager::InvokePointerMoveCallbacks(
        mouse.identifier, InputManager::MakePointerAxisKey(mouse.raw_mouse_slot, InputPointerAxis::X), dx);
    if (dy != 0.0f)
      InputManager::InvokePointerMoveCallbacks(
        mouse.identifier, InputManager::MakePointerAxisKey(mouse.raw_mouse_slot, InputPointerAxis::Y), dy);

    const auto [virtual_x, virtual_y] = InputManager::UpdateRawPointerVirtualPosition(mouse.raw_mouse_slot, dx, dy);
    InputManager::InvokePointerAbsoluteCallbacksLocal(mouse.identifier, virtual_x, virtual_y);
  }
}

std::unique_ptr<InputSource> InputSource::CreateEvdevRawInputSource()
{
  return std::make_unique<EvdevRawInputSource>();
}
