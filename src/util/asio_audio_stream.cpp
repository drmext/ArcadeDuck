// SPDX-FileCopyrightText: 2026 StillJC
// SPDX-License-Identifier: GPL-3.0-only

#include "audio_stream.h"

#include "common/assert.h"
#include "common/error.h"
#include "common/log.h"
#include "common/windows_headers.h"

#include <avrt.h>
#include <objbase.h>

#include "asiosys.h"
#include "asio.h"
#include "asiodrivers.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "avrt.lib")

Log_SetChannel(ASIOAudioStream);

extern AsioDrivers* asioDrivers;
bool loadAsioDriver(char* name);

static std::mutex s_asio_mutex;

static bool EnsureAsioDriverList()
{
  if (!asioDrivers)
    asioDrivers = new AsioDrivers();
  return asioDrivers != nullptr;
}

namespace {

class ASIOAudioStream;

ASIOAudioStream* s_active_stream = nullptr;

class ASIOAudioStream final : public AudioStream
{
public:
  ASIOAudioStream(u32 sample_rate, const AudioStreamParameters& parameters);
  ~ASIOAudioStream() override;

  void SetPaused(bool paused) override;

  bool OpenDevice(const char* device_name, Error* error);

  void BufferSwitch(long index);
  void SampleRateChanged(ASIOSampleRate rate);
  long AsioMessage(long selector, long value);

private:
  static constexpr u32 NUM_CHANNELS = 2;

  bool OpenDriver(Error* error);
  void CloseDriver();
  void HostThread(Error* error, std::promise<bool> opened);
  bool ConvertAndWrite(long index);
  static bool WriteChannel(void* dest, ASIOSampleType type, const SampleType* src, u32 channel, long frames);
  static void ZeroChannel(void* dest, ASIOSampleType type, long frames);

  std::mutex m_mutex;
  std::string m_device_name;
  std::thread m_thread;
  std::atomic_bool m_stop_thread{false};
  std::atomic_bool m_stream_paused{false};
  std::atomic_bool m_reset_requested{false};
  HANDLE m_wake_event = nullptr;
  HWND m_hwnd = nullptr;
  long m_buffer_frames = 0;
  ASIOSampleType m_sample_type = ASIOSTInt16LSB;
  ASIOBufferInfo m_buffer_infos[NUM_CHANNELS] = {};
  ASIOChannelInfo m_channel_infos[NUM_CHANNELS] = {};
  bool m_post_output = false;
  bool m_initialized = false;
  std::atomic_bool m_mmcss_attempted{false};
  std::vector<SampleType> m_read_buffer;
};

void BufferSwitchCallback(long index, ASIOBool processNow)
{
  ASIOTime time_info = {};
  if (ASIOGetSamplePosition(&time_info.timeInfo.samplePosition, &time_info.timeInfo.systemTime) == ASE_OK)
    time_info.timeInfo.flags = kSystemTimeValid | kSamplePositionValid;
  if (s_active_stream)
    s_active_stream->BufferSwitch(index);
}

ASIOTime* BufferSwitchTimeInfoCallback(ASIOTime* params, long index, ASIOBool processNow)
{
  if (s_active_stream)
    s_active_stream->BufferSwitch(index);
  return params;
}

void SampleRateChangedCallback(ASIOSampleRate rate)
{
  if (s_active_stream)
    s_active_stream->SampleRateChanged(rate);
}

long AsioMessageCallback(long selector, long value, void* message, double* opt)
{
  if (s_active_stream)
    return s_active_stream->AsioMessage(selector, value);

  switch (selector)
  {
    case kAsioSelectorSupported:
      return (value == kAsioResetRequest || value == kAsioEngineVersion || value == kAsioResyncRequest ||
              value == kAsioLatenciesChanged || value == kAsioSupportsTimeInfo || value == kAsioSupportsTimeCode ||
              value == kAsioSupportsInputMonitor) ?
               1L :
               0L;
    case kAsioEngineVersion:
      return 2L;
    default:
      return 0L;
  }
}

} // namespace

ASIOAudioStream::ASIOAudioStream(u32 sample_rate, const AudioStreamParameters& parameters)
  : AudioStream(sample_rate, parameters)
{
}

ASIOAudioStream::~ASIOAudioStream()
{
  if (m_thread.joinable())
  {
    m_stop_thread.store(true, std::memory_order_release);
    if (m_wake_event)
      SetEvent(m_wake_event);
    m_thread.join();
  }

  if (m_wake_event)
    CloseHandle(m_wake_event);
}

bool ASIOAudioStream::OpenDevice(const char* device_name, Error* error)
{
  if (m_parameters.expansion_mode != AudioExpansionMode::Disabled)
  {
    Error::SetStringView(error, "ASIO output supports stereo only. Disable audio expansion.");
    return false;
  }

  if (m_sample_rate != 44100)
  {
    Error::SetStringFmt(error, "ASIO output requires 44100 Hz, not {} Hz.", m_sample_rate);
    return false;
  }

  m_wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!m_wake_event)
  {
    Error::SetStringView(error, "CreateEvent() failed.");
    return false;
  }

  if (device_name)
    m_device_name = device_name;

  std::promise<bool> opened;
  std::future<bool> result = opened.get_future();
  m_thread = std::thread(&ASIOAudioStream::HostThread, this, error, std::move(opened));
  if (result.get())
    return true;

  m_thread.join();
  return false;
}

bool ASIOAudioStream::OpenDriver(Error* error)
{
  std::lock_guard lock(s_asio_mutex);
  if (s_active_stream && s_active_stream != this)
  {
    Error::SetStringView(error, "another ASIO stream is already open");
    return false;
  }

  if (!EnsureAsioDriverList())
  {
    Error::SetStringView(error, "failed to enumerate ASIO drivers");
    return false;
  }

  const long driver_count = asioDrivers->asioGetNumDev();
  if (driver_count <= 0)
  {
    Error::SetStringView(error, "no ASIO driver is installed");
    return false;
  }

  char driver_name[MAXDRVNAMELEN] = {};
  if (m_device_name.empty())
  {
    if (asioDrivers->asioGetDriverName(0, driver_name, MAXDRVNAMELEN) != 0)
    {
      Error::SetStringView(error, "failed to read the first ASIO driver name");
      return false;
    }
  }
  else
  {
    bool found = false;
    for (long i = 0; i < driver_count; i++)
    {
      char name[MAXDRVNAMELEN] = {};
      if (asioDrivers->asioGetDriverName(i, name, MAXDRVNAMELEN) == 0 && m_device_name == name)
      {
        std::memcpy(driver_name, name, sizeof(driver_name));
        found = true;
        break;
      }
    }
    if (!found)
    {
      Error::SetStringFmt(error, "ASIO driver '{}' was not found", m_device_name);
      return false;
    }
  }

  if (!loadAsioDriver(driver_name))
  {
    Error::SetStringFmt(error, "failed to load ASIO driver '{}'", driver_name);
    return false;
  }

  ASIODriverInfo driver_info = {};
  driver_info.asioVersion = 2;
  driver_info.sysRef = m_hwnd;
  if (ASIOInit(&driver_info) != ASE_OK)
  {
    Error::SetStringFmt(error, "ASIOInit() failed for '{}': {}", driver_name, driver_info.errorMessage);
    ASIOExit();
    return false;
  }

  long input_channels = 0, output_channels = 0;
  if (ASIOGetChannels(&input_channels, &output_channels) != ASE_OK || output_channels < static_cast<long>(NUM_CHANNELS))
  {
    Error::SetStringFmt(error, "ASIO driver '{}' does not provide stereo output", driver_name);
    ASIOExit();
    return false;
  }

  if (ASIOCanSampleRate(44100.0) != ASE_OK)
  {
    Error::SetStringFmt(error, "ASIO driver '{}' does not support 44100 Hz", driver_name);
    ASIOExit();
    return false;
  }

  ASIOSampleRate current_rate = 0.0;
  if (ASIOGetSampleRate(&current_rate) != ASE_OK || current_rate != 44100.0)
  {
    if (ASIOSetSampleRate(44100.0) != ASE_OK)
    {
      Error::SetStringFmt(error, "ASIO driver '{}' refused 44100 Hz", driver_name);
      ASIOExit();
      return false;
    }
  }

  long min_size = 0, max_size = 0, preferred_size = 0, granularity = 0;
  if (ASIOGetBufferSize(&min_size, &max_size, &preferred_size, &granularity) != ASE_OK || preferred_size <= 0)
  {
    Error::SetStringFmt(error, "ASIO driver '{}' did not report a buffer size", driver_name);
    ASIOExit();
    return false;
  }

  INFO_LOG("ASIO driver '{}': buffer min {} preferred {} max {} granularity {} frames", driver_name, min_size,
           preferred_size, max_size, granularity);

  const bool use_minimum = m_parameters.output_latency_minimal ||
                           m_parameters.stretch_mode == AudioStretchMode::LowLatency;
  m_buffer_frames = use_minimum ? min_size : preferred_size;
  if (m_buffer_frames < min_size)
    m_buffer_frames = min_size;
  if (max_size > 0 && m_buffer_frames > max_size)
    m_buffer_frames = max_size;

  for (u32 i = 0; i < NUM_CHANNELS; i++)
  {
    m_buffer_infos[i].isInput = ASIOFalse;
    m_buffer_infos[i].channelNum = static_cast<long>(i);
    m_buffer_infos[i].buffers[0] = m_buffer_infos[i].buffers[1] = nullptr;
  }

  ASIOCallbacks callbacks = {};
  callbacks.bufferSwitch = &BufferSwitchCallback;
  callbacks.sampleRateDidChange = &SampleRateChangedCallback;
  callbacks.asioMessage = &AsioMessageCallback;
  callbacks.bufferSwitchTimeInfo = &BufferSwitchTimeInfoCallback;

  s_active_stream = this;
  if (ASIOCreateBuffers(m_buffer_infos, static_cast<long>(NUM_CHANNELS), m_buffer_frames, &callbacks) != ASE_OK)
  {
    s_active_stream = nullptr;
    Error::SetStringFmt(error, "ASIOCreateBuffers() failed for '{}'", driver_name);
    ASIOExit();
    return false;
  }

  for (u32 i = 0; i < NUM_CHANNELS; i++)
  {
    m_channel_infos[i].channel = static_cast<long>(i);
    m_channel_infos[i].isInput = ASIOFalse;
    if (ASIOGetChannelInfo(&m_channel_infos[i]) != ASE_OK)
    {
      s_active_stream = nullptr;
      ASIODisposeBuffers();
      ASIOExit();
      Error::SetStringFmt(error, "ASIOGetChannelInfo() failed for '{}'", driver_name);
      return false;
    }
  }

  m_sample_type = m_channel_infos[0].type;
  if (m_channel_infos[1].type != m_sample_type ||
      (m_sample_type != ASIOSTInt16LSB && m_sample_type != ASIOSTInt24LSB && m_sample_type != ASIOSTInt32LSB &&
       m_sample_type != ASIOSTFloat32LSB && m_sample_type != ASIOSTInt32LSB24))
  {
    s_active_stream = nullptr;
    ASIODisposeBuffers();
    ASIOExit();
    Error::SetStringFmt(error, "ASIO driver '{}' uses an unsupported sample type", driver_name);
    return false;
  }

  m_post_output = (ASIOOutputReady() == ASE_OK);
  m_read_buffer.resize(static_cast<size_t>(m_buffer_frames) * NUM_CHANNELS);

  SetBackendPeriodFrames(static_cast<u32>(m_buffer_frames));
  if (!m_initialized)
  {
    BaseInitialize(&StereoSampleReaderImpl);
    m_initialized = true;
  }

  INFO_LOG("ASIO driver '{}': buffer {} frames ({:.2f} ms), sample type {}, output ready {}", driver_name,
           m_buffer_frames, static_cast<double>(m_buffer_frames) * 1000.0 / 44100.0, static_cast<int>(m_sample_type),
           m_post_output);

  long input_latency = 0, output_latency = 0;
  if (ASIOGetLatencies(&input_latency, &output_latency) == ASE_OK)
  {
    INFO_LOG("ASIO driver '{}': latency input {} output {} frames ({:.2f} ms output)", driver_name, input_latency,
             output_latency, static_cast<double>(output_latency) * 1000.0 / 44100.0);
  }

  // Spec: fill output buffer B before ASIOStart(). Zero both so the first callbacks play silence.
  for (long index = 0; index < 2; index++)
  {
    for (u32 ch = 0; ch < NUM_CHANNELS; ch++)
      ZeroChannel(m_buffer_infos[ch].buffers[index], m_sample_type, m_buffer_frames);
  }

  if (!m_stream_paused.load(std::memory_order_acquire) && ASIOStart() != ASE_OK)
  {
    s_active_stream = nullptr;
    ASIODisposeBuffers();
    ASIOExit();
    Error::SetStringFmt(error, "ASIOStart() failed for '{}'", driver_name);
    return false;
  }

  if (ASIOGetLatencies(&input_latency, &output_latency) == ASE_OK)
  {
    INFO_LOG("ASIO driver '{}': latency after start input {} output {} frames ({:.2f} ms output)", driver_name,
             input_latency, output_latency, static_cast<double>(output_latency) * 1000.0 / 44100.0);
  }

  return true;
}

void ASIOAudioStream::CloseDriver()
{
  std::lock_guard lock(s_asio_mutex);
  if (s_active_stream == this)
  {
    ASIOStop();
    ASIODisposeBuffers();
    ASIOExit();
    s_active_stream = nullptr;
  }
}

void ASIOAudioStream::HostThread(Error* error, std::promise<bool> opened)
{
  const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const bool com_initialized = SUCCEEDED(com_hr);
  if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE)
  {
    Error::SetHResult(error, "CoInitializeEx() failed: ", com_hr);
    opened.set_value(false);
    return;
  }

  WNDCLASSW wc = {};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"ArcadeDuckASIO";
  RegisterClassW(&wc);
  m_hwnd = CreateWindowExW(0, L"ArcadeDuckASIO", L"ArcadeDuckASIO", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                           wc.hInstance, nullptr);

  const bool is_open = OpenDriver(error);
  opened.set_value(is_open);
  if (!is_open)
  {
    if (m_hwnd)
    {
      DestroyWindow(m_hwnd);
      m_hwnd = nullptr;
    }
    if (com_initialized)
      CoUninitialize();
    return;
  }

  while (!m_stop_thread.load(std::memory_order_acquire))
  {
    MsgWaitForMultipleObjects(1, &m_wake_event, FALSE, 50, QS_ALLINPUT);
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }

    if (m_reset_requested.exchange(false, std::memory_order_acq_rel))
      WARNING_LOG("ASIO driver requested a reset.");
  }

  CloseDriver();
  if (m_hwnd)
  {
    DestroyWindow(m_hwnd);
    m_hwnd = nullptr;
  }
  if (com_initialized)
    CoUninitialize();
}

void ASIOAudioStream::BufferSwitch(long index)
{
  if (!m_mmcss_attempted.exchange(true, std::memory_order_acq_rel))
  {
    DWORD task_index = 0;
    // Callback runs on the driver thread. Revert must happen on that same thread, which we do not own.
    if (!AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index))
      WARNING_LOG("AvSetMmThreadCharacteristics() failed: {}", GetLastError());
  }

  ConvertAndWrite(index);
  if (m_post_output)
    ASIOOutputReady();
}

void ASIOAudioStream::SampleRateChanged(ASIOSampleRate rate)
{
  WARNING_LOG("ASIO sample rate changed to {}.", rate);
}

long ASIOAudioStream::AsioMessage(long selector, long value)
{
  switch (selector)
  {
    case kAsioSelectorSupported:
      return (value == kAsioResetRequest || value == kAsioEngineVersion || value == kAsioResyncRequest ||
              value == kAsioLatenciesChanged || value == kAsioSupportsTimeInfo || value == kAsioSupportsTimeCode ||
              value == kAsioSupportsInputMonitor) ?
               1L :
               0L;
    case kAsioEngineVersion:
      return 2L;
    case kAsioResetRequest:
      m_reset_requested.store(true, std::memory_order_release);
      if (m_wake_event)
        SetEvent(m_wake_event);
      return 1L;
    case kAsioResyncRequest:
    case kAsioLatenciesChanged:
      return 1L;
    case kAsioSupportsTimeInfo:
      return 1L;
    default:
      return 0L;
  }
}

bool ASIOAudioStream::ConvertAndWrite(long index)
{
  if (m_buffer_frames <= 0)
    return false;

  if (m_stream_paused.load(std::memory_order_acquire))
  {
    for (u32 ch = 0; ch < NUM_CHANNELS; ch++)
      ZeroChannel(m_buffer_infos[ch].buffers[index], m_sample_type, m_buffer_frames);
    return true;
  }

  ReadFrames(m_read_buffer.data(), static_cast<u32>(m_buffer_frames));
  for (u32 ch = 0; ch < NUM_CHANNELS; ch++)
  {
    if (!WriteChannel(m_buffer_infos[ch].buffers[index], m_sample_type, m_read_buffer.data(), ch, m_buffer_frames))
      ZeroChannel(m_buffer_infos[ch].buffers[index], m_sample_type, m_buffer_frames);
  }
  return true;
}

bool ASIOAudioStream::WriteChannel(void* dest, ASIOSampleType type, const SampleType* src, u32 channel, long frames)
{
  if (!dest)
    return false;

  switch (type)
  {
    case ASIOSTInt16LSB:
    {
      auto* out = static_cast<s16*>(dest);
      for (long i = 0; i < frames; i++)
        out[i] = src[(static_cast<u32>(i) * NUM_CHANNELS) + channel];
      return true;
    }
    case ASIOSTInt24LSB:
    {
      auto* out = static_cast<u8*>(dest);
      for (long i = 0; i < frames; i++)
      {
        const s32 sample = static_cast<s32>(src[(static_cast<u32>(i) * NUM_CHANNELS) + channel]) << 8;
        out[0] = static_cast<u8>(sample);
        out[1] = static_cast<u8>(sample >> 8);
        out[2] = static_cast<u8>(sample >> 16);
        out += 3;
      }
      return true;
    }
    case ASIOSTInt32LSB:
    case ASIOSTInt32LSB24:
    {
      auto* out = static_cast<s32*>(dest);
      const int shift = (type == ASIOSTInt32LSB24) ? 8 : 16;
      for (long i = 0; i < frames; i++)
        out[i] = static_cast<s32>(src[(static_cast<u32>(i) * NUM_CHANNELS) + channel]) << shift;
      return true;
    }
    case ASIOSTFloat32LSB:
    {
      auto* out = static_cast<float*>(dest);
      for (long i = 0; i < frames; i++)
        out[i] = static_cast<float>(src[(static_cast<u32>(i) * NUM_CHANNELS) + channel]) / 32768.0f;
      return true;
    }
    default:
      return false;
  }
}

void ASIOAudioStream::ZeroChannel(void* dest, ASIOSampleType type, long frames)
{
  if (!dest || frames <= 0)
    return;

  size_t bytes = 0;
  switch (type)
  {
    case ASIOSTInt16LSB:
      bytes = static_cast<size_t>(frames) * 2;
      break;
    case ASIOSTInt24LSB:
      bytes = static_cast<size_t>(frames) * 3;
      break;
    case ASIOSTInt32LSB:
    case ASIOSTInt32LSB24:
    case ASIOSTFloat32LSB:
      bytes = static_cast<size_t>(frames) * 4;
      break;
    default:
      return;
  }
  std::memset(dest, 0, bytes);
}

void ASIOAudioStream::SetPaused(bool paused)
{
  std::lock_guard lock(m_mutex);
  if (m_stream_paused.load(std::memory_order_relaxed) == paused)
    return;

  m_stream_paused.store(paused, std::memory_order_release);
  m_paused = paused;

  std::lock_guard asio_lock(s_asio_mutex);
  if (s_active_stream != this)
    return;

  const ASIOError err = paused ? ASIOStop() : ASIOStart();
  if (err != ASE_OK)
    ERROR_LOG("ASIO{}() failed: {}", paused ? "Stop" : "Start", static_cast<int>(err));
}

std::vector<AudioStream::DeviceInfo> AudioStream::GetASIOOutputDevices()
{
  std::vector<DeviceInfo> ret;
  std::lock_guard lock(s_asio_mutex);
  if (!EnsureAsioDriverList())
    return ret;

  const long count = asioDrivers->asioGetNumDev();
  for (long i = 0; i < count; i++)
  {
    char name[MAXDRVNAMELEN] = {};
    if (asioDrivers->asioGetDriverName(i, name, MAXDRVNAMELEN) != 0 || name[0] == 0)
      continue;
    ret.emplace_back(name, name, 0u);
  }
  return ret;
}

std::unique_ptr<AudioStream> AudioStream::CreateASIOAudioStream(u32 sample_rate, const AudioStreamParameters& parameters,
                                                                const char* device_name, Error* error)
{
  std::unique_ptr<ASIOAudioStream> stream = std::make_unique<ASIOAudioStream>(sample_rate, parameters);
  if (!stream->OpenDevice(device_name, error))
    stream.reset();
  return stream;
}
