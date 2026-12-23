// SwiftCap for Windows 11 x64. Build with LLVM-MinGW from this directory.
// windres SwiftCap.rc -O coff -o SwiftCap.res
// clang++ -std=c++17 -O2 -static -s -municode -mwindows -D_WIN32_WINNT=0x0A00
// recorder.cpp SwiftCap.res -o SwiftCap.exe -ld3d11 -ldxgi -lmfplat
// -lmfreadwrite -lmfuuid -lole32 -lgdi32 -lshell32 -lwinmm -ldwmapi -luuid
// -lgdiplus -lshlwapi
// On a hybrid laptop choose the GPU driving the primary display under
// Settings > System > Display > Graphics.
// --benchmark or --benchmark720 runs capture for five seconds and replaces
// pixels with a test pattern before encoding. Run the benchmark in a writable
// directory without a SwiftCap-test.mp4 file. Exit code 0 indicates no missed
// frames.

#define NOMINMAX
#include <atomic>
#include <cstdio>
#include <d3d10.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_5.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlobj.h>
#include <string>
#include <windows.h>
#include <wrl/client.h>
using namespace Microsoft::WRL;
using namespace std;
struct Failure {
  HRESULT hr;
  int line;
};
#define CHECK(x)                                                               \
  do {                                                                         \
    HRESULT result = (x);                                                      \
    if (FAILED(result))                                                        \
      throw Failure{result, __LINE__};                                         \
  } while (0)
atomic<bool> stopping;
atomic<int> frames, skipped;
atomic<ULONGLONG> started;
int ow = 1600, oh = 900, width, height, fps = 60, rate = 16;
wstring path;
HWND panel;
bool bench, benchCursor;
bool captureCursor = true;
#include <algorithm>
#include <audioclient.h>
#include <cmath>
#include <mmdeviceapi.h>
#include <vector>

bool captureMic, captureSystem, benchAudio, audioError;
struct AudioTrack {
  static constexpr int hz = 48000, capacity = hz * 2, block = 1024;
  ComPtr<IAudioClient> clients[2];
  ComPtr<IAudioCaptureClient> inputs[2];
  std::vector<int> mix;
  DWORD stream = 0;
  long long origin = 0, written = 0;
  ~AudioTrack() {
    for (auto &c : clients)
      if (c)
        c->Stop();
  }
  bool enabled() const { return captureMic || captureSystem || benchAudio; }
  void openDevices() {
    ComPtr<IMMDeviceEnumerator> devices;
    CHECK(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                           CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devices)));
    WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, hz, hz * 4, 4, 16, 0};
    for (int i = 0; i < 2; ++i) {
      if (!(i == 0 ? captureSystem : captureMic))
        continue;
      ComPtr<IMMDevice> endpoint;
      CHECK(devices->GetDefaultAudioEndpoint(i == 0 ? eRender : eCapture,
                                             eConsole, &endpoint));
      CHECK(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER,
                               nullptr, (void **)clients[i].GetAddressOf()));
      // Shared-mode conversion and high-quality resampling.
      constexpr DWORD autoConvertPcm = 0x80000000,
                      srcDefaultQuality = 0x08000000;
      DWORD flags = autoConvertPcm | srcDefaultQuality;
      if (i == 0)
        flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
      CHECK(clients[i]->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000, 0,
                                   &format, nullptr));
      CHECK(clients[i]->GetService(IID_PPV_ARGS(&inputs[i])));
    }
  }
  void configure(IMFSinkWriter *writer) {
    if (!enabled())
      return;
    if (!benchAudio)
      openDevices();
    mix.resize(capacity * 2);
    for (bool compressed : {true, false}) {
      ComPtr<IMFMediaType> type;
      CHECK(MFCreateMediaType(&type));
      CHECK(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
      CHECK(type->SetGUID(MF_MT_SUBTYPE,
                          compressed ? MFAudioFormat_AAC : MFAudioFormat_PCM));
      CHECK(type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2));
      CHECK(type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, hz));
      CHECK(type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
      CHECK(type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                            compressed ? 24000 : hz * 4));
      if (compressed)
        CHECK(writer->AddStream(type.Get(), &stream));
      else {
        CHECK(type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4));
        CHECK(writer->SetInputMediaType(stream, type.Get(), nullptr));
      }
    }
    for (auto &c : clients)
      if (c)
        CHECK(c->Start());
  }
  void drain() {
    for (auto &input : inputs) {
      if (!input)
        continue;
      UINT32 next = 0;
      CHECK(input->GetNextPacketSize(&next));
      while (next) {
        BYTE *data = nullptr;
        UINT32 count = 0;
        DWORD flags = 0;
        UINT64 timestamp = 0;
        CHECK(input->GetBuffer(&data, &count, &flags, nullptr, &timestamp));
        if (origin && data &&
            !(flags & (AUDCLNT_BUFFERFLAGS_SILENT |
                       AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR))) {
          auto first = ((long long)timestamp - origin) * hz / 10000000;
          auto pcm = reinterpret_cast<const short *>(data);
          for (UINT32 i = 0; i < count; ++i) {
            auto frame = first + i;
            if (frame < written || frame >= written + capacity)
              continue;
            auto pos = (frame % capacity) * 2;
            mix[pos] += pcm[2 * i];
            mix[pos + 1] += pcm[2 * i + 1];
          }
        }
        CHECK(input->ReleaseBuffer(count));
        CHECK(input->GetNextPacketSize(&next));
      }
    }
  }
  void writeTo(IMFSinkWriter *writer, long long end, bool flush = false) {
    if (!enabled() || !origin)
      return;
    drain();
    // Wait for overlapping packets from both endpoints before writing.
    if (!flush)
      end -= hz / 10;
    while (end - written >= (flush ? 1 : block)) {
      int count = (int)std::min<long long>(block, end - written);
      DWORD bytes = count * 4;
      ComPtr<IMFMediaBuffer> buffer;
      CHECK(MFCreateMemoryBuffer(bytes, &buffer));
      BYTE *memory = nullptr;
      CHECK(buffer->Lock(&memory, nullptr, nullptr));
      auto pcm = reinterpret_cast<short *>(memory);
      for (int i = 0; i < count; ++i) {
        auto pos = ((written + i) % capacity) * 2;
        for (int c = 0; c < 2; ++c) {
          int value = mix[pos + c];
          mix[pos + c] = 0;
          if (benchAudio) {
            double time = (double)(written + i) / hz;
            value = (int)(4500 * (std::sin(time * 2764.6015) +
                                  std::sin(time * 5529.2031)));
          }
          pcm[i * 2 + c] = (short)std::clamp(value, -32768, 32767);
        }
      }
      CHECK(buffer->Unlock());
      CHECK(buffer->SetCurrentLength(bytes));
      ComPtr<IMFSample> sample;
      CHECK(MFCreateSample(&sample));
      CHECK(sample->AddBuffer(buffer.Get()));
      auto time = written * 10000000 / hz;
      CHECK(sample->SetSampleTime(time));
      CHECK(
          sample->SetSampleDuration((written + count) * 10000000 / hz - time));
      CHECK(writer->WriteSample(stream, sample.Get()));
      written += count;
    }
  }
};

struct Engine {
  AudioTrack audio;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<IDXGIOutputDuplication> dup;
  ComPtr<ID3D11VideoDevice> vd;
  ComPtr<ID3D11VideoContext> vc;
  ComPtr<ID3D11VideoProcessorEnumerator> en;
  ComPtr<ID3D11VideoProcessor> proc;
  ComPtr<ID3D11Texture2D> screen;
  ComPtr<ID3D11VideoProcessorInputView> input;
  ComPtr<IMFDXGIDeviceManager> manager;
  ComPtr<IMFSinkWriter> writer;
  DWORD stream = 0;
  D3D11_TEXTURE2D_DESC desc{};
  ComPtr<IDXGISurface1> cursorSurface;
  DXGI_OUTDUPL_POINTER_POSITION pointer{};

  void drawCursor(HCURSOR cursor, POINT position) {
    HDC dc = nullptr;
    CHECK(cursorSurface->GetDC(FALSE, &dc));
    BOOL drawn = DrawIconEx(dc, position.x, position.y, cursor, 0, 0, 0,
                            nullptr, DI_NORMAL);
    CHECK(cursorSurface->ReleaseDC(nullptr));
    if (!drawn)
      CHECK(E_FAIL);
  }

  void init() {
    ComPtr<IDXGIFactory1> factory;
    CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIOutput1> output;
    for (UINT i = 0; !output; i++) {
      ComPtr<IDXGIAdapter1> a;
      CHECK(factory->EnumAdapters1(i, &a));
      for (UINT j = 0;; j++) {
        ComPtr<IDXGIOutput> o;
        if (FAILED(a->EnumOutputs(j, &o)))
          break;
        DXGI_OUTPUT_DESC d;
        CHECK(o->GetDesc(&d));
        if (!d.AttachedToDesktop || d.DesktopCoordinates.left ||
            d.DesktopCoordinates.top)
          continue;
        CHECK(o.As(&output));
        CHECK(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr,
                                &ctx));
        break;
      }
    }
    ComPtr<ID3D10Multithread> mt;
    CHECK(ctx.As(&mt));
    mt->SetMultithreadProtected(TRUE);
    {
      CHECK(output->DuplicateOutput(dev.Get(), &dup));
      DXGI_OUTDUPL_DESC dd;
      dup->GetDesc(&dd);
      if (dd.ModeDesc.Width != width || dd.ModeDesc.Height != height)
        throw Failure{E_INVALIDARG, __LINE__};
    }
    CHECK(dev.As(&vd));
    CHECK(ctx.As(&vc));
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = width;
    cd.InputHeight = height;
    cd.OutputWidth = ow;
    cd.OutputHeight = oh;
    cd.InputFrameRate = cd.OutputFrameRate = {(UINT)fps, 1};
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    CHECK(vd->CreateVideoProcessorEnumerator(&cd, &en));
    CHECK(vd->CreateVideoProcessor(en.Get(), 0, &proc));
    vc->VideoProcessorSetStreamAutoProcessingMode(proc.Get(), 0, FALSE);
    // Fit the source inside the canvas without stretching it.
    int fitWidth = min(ow, (int)((long long)width * oh / height)) & ~1;
    int fitHeight = min(oh, (int)((long long)height * ow / width)) & ~1;
    LONG x = ((ow - fitWidth) / 2) & ~1, y = ((oh - fitHeight) / 2) & ~1;
    RECT destination{x, y, x + fitWidth, y + fitHeight};
    vc->VideoProcessorSetStreamDestRect(proc.Get(), 0, TRUE, &destination);
    D3D11_VIDEO_COLOR black{};
    black.RGBA.A = 1;
    vc->VideoProcessorSetOutputBackgroundColor(proc.Get(), FALSE, &black);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{};
    cs.YCbCr_Matrix = 1;
    vc->VideoProcessorSetOutputColorSpace(proc.Get(), &cs);
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (captureCursor && (!bench || benchCursor))
      desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
    CHECK(dev->CreateTexture2D(&desc, nullptr, &screen));
    if (captureCursor && (!bench || benchCursor))
      CHECK(screen.As(&cursorSurface));
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
    iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    CHECK(
        vd->CreateVideoProcessorInputView(screen.Get(), en.Get(), &iv, &input));
    desc.Width = ow;
    desc.Height = oh;
    desc.MiscFlags = 0;
    desc.Format = DXGI_FORMAT_NV12;
    UINT token;
    CHECK(MFCreateDXGIDeviceManager(&token, &manager));
    CHECK(manager->ResetDevice(dev.Get(), token));
    ComPtr<IMFAttributes> attrs;
    CHECK(MFCreateAttributes(&attrs, 4));
    CHECK(attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE));

    CHECK(attrs->SetUINT32(MF_LOW_LATENCY, TRUE));
    CHECK(attrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, manager.Get()));
    CHECK(
        MFCreateSinkWriterFromURL(path.c_str(), nullptr, attrs.Get(), &writer));
    for (int i = 0; i < 2; i++) {
      ComPtr<IMFMediaType> type;
      CHECK(MFCreateMediaType(&type));
      CHECK(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
      CHECK(type->SetGUID(MF_MT_SUBTYPE,
                          i ? MFVideoFormat_NV12 : MFVideoFormat_H264));
      CHECK(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, ow, oh));
      CHECK(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, fps, 1));
      CHECK(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
      CHECK(
          type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
      CHECK(type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
      if (!i) {
        CHECK(type->SetUINT32(MF_MT_AVG_BITRATE, rate * 1000000));

        CHECK(writer->AddStream(type.Get(), &stream));
      } else
        CHECK(writer->SetInputMediaType(stream, type.Get(), nullptr));
    }
    audioError = true;
    audio.configure(writer.Get());
    CHECK(writer->BeginWriting());
    audioError = false;
  }
  void encode(long long n) {
    ComPtr<ID3D11Texture2D> yuv;
    CHECK(dev->CreateTexture2D(&desc, nullptr, &yuv));
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
    ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorOutputView> view;
    CHECK(vd->CreateVideoProcessorOutputView(yuv.Get(), en.Get(), &ov, &view));
    D3D11_VIDEO_PROCESSOR_STREAM s{};
    s.Enable = TRUE;
    s.pInputSurface = input.Get();
    CHECK(vc->VideoProcessorBlt(proc.Get(), view.Get(), 0, 1, &s));
    ComPtr<IMFMediaBuffer> buf;
    CHECK(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), yuv.Get(), 0,
                                    FALSE, &buf));
    CHECK(buf->SetCurrentLength(ow * oh * 3 / 2));
    ComPtr<IMFSample> sample;
    CHECK(MFCreateSample(&sample));
    CHECK(sample->AddBuffer(buf.Get()));
    CHECK(sample->SetSampleTime(n * 10000000 / fps));
    CHECK(sample->SetSampleDuration((n + 1) * 10000000 / fps -
                                    n * 10000000 / fps));
    CHECK(writer->WriteSample(stream, sample.Get()));
  }
  void run() {
    init();
    try {
      ComPtr<ID3D11RenderTargetView> rt;
      if (bench)
        CHECK(dev->CreateRenderTargetView(screen.Get(), nullptr, &rt));
      LARGE_INTEGER freq, start, t;
      QueryPerformanceFrequency(&freq);
      QueryPerformanceCounter(&start);
      started = GetTickCount64();
      long long n = 0;
      int retries = 0;
      while (!stopping) {
        QueryPerformanceCounter(&t);
        auto now = t.QuadPart - start.QuadPart;
        if (now * fps < n * freq.QuadPart) {
          Sleep(1);
          continue;
        }
        long long due = now * fps / freq.QuadPart;
        if (frames) {
          skipped += int(due - n);
          n = due;
        }
        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(frames ? 0 : 100, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
          if (!frames) {
            if (++retries > 40)
              throw Failure{DXGI_ERROR_WAIT_TIMEOUT, __LINE__};
            QueryPerformanceCounter(&start);
            started = GetTickCount64();
            n = 0;
            continue;
          }
        } else {
          CHECK(hr);
          ComPtr<ID3D11Texture2D> src;
          CHECK(res.As(&src));
          ctx->CopyResource(screen.Get(), src.Get());
          CHECK(dup->ReleaseFrame());
          if (fi.LastMouseUpdateTime.QuadPart)
            pointer = fi.PointerPosition;
          // DXGI reports Visible when the cursor needs a separate overlay.
          if (!bench && captureCursor && pointer.Visible) {
            CURSORINFO cursor{sizeof(cursor)};
            if (GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING))
              drawCursor(cursor.hCursor, pointer.Position);
          }
        }
        if (bench) {
          float color[] = {float(n % 100) / 100, 0.24f, 0.6f, 1};
          ctx->ClearRenderTargetView(rt.Get(), color);
          if (benchCursor && captureCursor)
            drawCursor(LoadCursorW(nullptr, IDC_ARROW), {100, 100});
        }
        if (!frames) {
          QueryPerformanceCounter(&start);
          audio.origin = (long long)((long double)start.QuadPart * 10000000 /
                                     freq.QuadPart);
          started = GetTickCount64();
        }
        encode(n++);
        frames++;
        audioError = audio.enabled();
        audio.writeTo(writer.Get(), n * AudioTrack::hz / fps);
        audioError = false;
        if (bench && n >= fps * 5)
          break;
      }
      audioError = audio.enabled();
      audio.writeTo(writer.Get(), n * AudioTrack::hz / fps, true);
      audioError = false;
    } catch (...) {
      writer->Finalize();
      throw;
    }
    CHECK(writer->Finalize());
  }
};

#include <algorithm>
#include <cmath>
#include <gdiplus.h>
#include <shlwapi.h>
#include <thread>
constexpr int W = 544, H = 615;
constexpr int cursorControl = 9, micControl = 10, systemControl = 11,
              controlCount = 12;
wstring folder, prefs, notice;
bool active = false, closing = false, keyOK = false, keyboard = false,
     tracking = false;
int quality = 1, hover = -1, pressed = -1, focus = 8;
struct ResolutionPreset {
  int width, height;
  const wchar_t *label;
};
constexpr ResolutionPreset resolutions[] = {{0, 0, L"Native"},
                                            {1280, 720, L"720p"},
                                            {1920, 1080, L"1080p"},
                                            {2560, 1440, L"1440p"},
                                            {3840, 2160, L"4K"}};
constexpr int frameRates[] = {24,  30,  60,  90,  120, 144,  165,
                              240, 360, 480, 600, 720, 1000, 1200};
int resolutionIndex = 0, requestedFps = 60, refresh = 60;
int bitrate(int level) {
  return (level + 1) * 8 * (oh > 1440 ? 3 : oh > 1080 ? 2 : 1);
}
void setup() {
  width = GetSystemMetrics(SM_CXSCREEN);
  height = GetSystemMetrics(SM_CYSCREEN);
  DEVMODEW mode{};
  mode.dmSize = sizeof(mode);
  if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) &&
      mode.dmDisplayFrequency > 1)
    refresh = min(1200, (int)mode.dmDisplayFrequency);
  else
    refresh = 60;
  const auto &preset = resolutions[resolutionIndex];
  ow = (preset.width ? preset.width : width) & ~1;
  oh = (preset.height ? preset.height : height) & ~1;
  fps = requestedFps ? min(requestedFps, refresh) : refresh;
  rate = bitrate(quality);
}
void saveSettings() {
  if (prefs.empty())
    return;
  WritePrivateProfileStringW(L"Audio", L"Microphone", captureMic ? L"1" : L"0",
                             prefs.c_str());
  WritePrivateProfileStringW(L"Audio", L"System", captureSystem ? L"1" : L"0",
                             prefs.c_str());
  WritePrivateProfileStringW(L"Video", L"Resolution",
                             to_wstring(resolutionIndex).c_str(),
                             prefs.c_str());
  WritePrivateProfileStringW(L"Video", L"FrameRate",
                             to_wstring(requestedFps).c_str(), prefs.c_str());
  WritePrivateProfileStringW(L"Video", L"Cursor", captureCursor ? L"1" : L"0",
                             prefs.c_str());
  WritePrivateProfileStringW(L"Video", L"Quality", to_wstring(quality).c_str(),
                             prefs.c_str());
}
using C = Gdiplus::Color;
using G = Gdiplus::Graphics;
const C bg(248, 245, 238);
int dpi = 96;
int px(int n) { return MulDiv(n, dpi, 96); }
struct Box {
  int x, y, w, h;
};
Box bounds(int i) {
  if (i == micControl || i == systemControl)
    return {i == micControl ? 44 : 275, 423, 225, 38};
  if (i == cursorControl)
    return {180, 372, 316, 36};
  if (i == 7)
    return {370, 16, 148, 36};
  if (i == 8)
    return {26, 537, 492, 54};
  if (i == 0 || i == 2)
    return {180, i == 0 ? 205 : 262, 316, 36};
  return {180 + 106 * (i - 4), 319, 104, 36};
}
bool selected(int i) { return i == 0 || i == 2 || i == 4 + quality; }
bool enabled(int i) {
  return i >= 0 && i < controlCount && i != 1 && i != 3 && !stopping &&
         (!active || i == 8);
}
void roundBox(G &g, float x, float y, float w, float h, float r, C color) {
  Gdiplus::GraphicsPath p;
  float d = 2 * r;
  p.AddArc(x, y, d, d, 180, 90);
  p.AddArc(x + w - d, y, d, d, 270, 90);
  p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
  p.AddArc(x, y + h - d, d, d, 90, 90);
  p.CloseFigure();
  Gdiplus::SolidBrush b(color);
  g.FillPath(&b, &p);
}
void box(G &g, Box a, C c, int r = 9) { roundBox(g, a.x, a.y, a.w, a.h, r, c); }
void dot(G &g, int x, int y, int radius, C c) {
  Gdiplus::SolidBrush b(c);
  g.FillEllipse(&b, x - radius, y - radius, radius * 2, radius * 2);
}
void line(G &g, int x, int y, int a, int b, C c, float weight = 1.6f) {
  Gdiplus::Pen p(c, weight);
  p.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound,
               Gdiplus::DashCapRound);
  g.DrawLine(&p, x, y, a, b);
}
void txt(G &g, Box a, const wstring &s, int size, C c, bool bold = false,
         bool center = false) {
  Gdiplus::Font font(bold ? L"Segoe UI Semibold" : L"Segoe UI", (float)size,
                     Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
  Gdiplus::StringFormat fmt;
  fmt.SetAlignment(center ? Gdiplus::StringAlignmentCenter
                          : Gdiplus::StringAlignmentNear);
  fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
  fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
  fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  Gdiplus::SolidBrush brush(c);
  g.DrawString(s.c_str(), -1, &font, Gdiplus::RectF(a.x, a.y, a.w, a.h), &fmt,
               &brush);
}
float blend[controlCount]{}, lit[controlCount]{};
ULONGLONG lastTick;
void animate() {
  if (!IsIconic(panel)) {
    lastTick = GetTickCount64();
    SetTimer(panel, 2, 15, nullptr);
    InvalidateRect(panel, nullptr, FALSE);
  }
}
wstring resolution(int w, int h) {
  return to_wstring(w) + L" \u00d7 " + to_wstring(h);
}

void card(G &g, Box a, int r, C color) {
  for (int j = 5; j > 0; --j)
    roundBox(g, a.x - j, a.y + 4 - j, a.w + 2 * j, a.h + 2 * j, r + j,
             C(11 - j, 85, 67, 43));
  box(g, a, color, r);
}
Gdiplus::Bitmap *headerLogo = nullptr;
void paint(HDC dc) {
  using namespace Gdiplus;
  Bitmap frame(px(W), px(H), PixelFormat32bppPARGB);
  {
    G g(&frame);
    g.ScaleTransform(dpi / 96.f, dpi / 96.f);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.Clear(bg);
    C ink(39, 49, 42), sage(87, 112, 94), sub(95, 101, 91),
        paper(255, 252, 246), well(236, 232, 223), rust(154, 74, 58);
    if (headerLogo)
      g.DrawImage(headerLogo, 23, 16, 38, 38);
    txt(g, {65, 9, 278, 48}, L"SwiftCap", 26, ink, true);
    card(g, {26, 74, 492, 98}, 17,
         active ? C(247, 232, 222) : C(228, 234, 222));
    C status = active ? rust : sage;
    dot(g, 54, 98, 4, status);
    txt(g, {65, 86, 235, 24},
        active ? (stopping ? L"SAVING" : (frames ? L"RECORDING" : L"STARTING"))
               : (notice.empty() ? L"READY" : notice),
        12, status, true);
    wstring title = L"Primary display",
            detail = resolution(width, height) + L"   /   " +
                     to_wstring(refresh) + L" Hz   /   MP4" +
                     (captureMic || captureSystem ? wstring(L" + audio")
                                                  : wstring());
    if (active) {
      auto a = started.load();
      auto sec = a ? (GetTickCount64() - a) / 1000 : 0;
      wchar_t t[64];
      swprintf(t, 64, L"%02llu:%02llu:%02llu", sec / 3600, sec / 60 % 60,
               sec % 60);
      title = t;
      detail = to_wstring(int(frames)) + L" frames   /   " +
               to_wstring(int(skipped)) + L" missed";
    }
    txt(g, {46, 108, 283, 30}, title, 21, ink, true);
    txt(g, {47, 136, 295, 25}, detail, 14, sub);
    // A small monitor illustration with layered hills.
    roundBox(g, 403, 93, 82, 53, 7, status);
    roundBox(g, 407, 97, 74, 45, 4, paper);
    dot(g, 461, 109, 7, C(213, 194, 163));
    GraphicsPath clip;
    clip.AddRectangle(Rect(407, 97, 74, 44));
    g.SetClip(&clip);
    SolidBrush back(C(173, 187, 164)), front(status);
    g.FillEllipse(&back, 426, 117, 74, 49);
    g.FillEllipse(&front, 391, 122, 70, 48);
    g.ResetClip();
    line(g, 444, 146, 444, 153, status, 4);
    line(g, 428, 154, 460, 154, status, 3);
    card(g, {26, 190, 492, 329}, 18, paper);
    const wchar_t *rows[] = {L"Resolution", L"Frame rate", L"Bitrate"};
    for (int j = 0; j < 3; j++) {
      int y = 223 + j * 57;
      txt(g, {44, y - 18, 124, 36}, rows[j], 16, ink, true);
      box(g, {176, y - 22, 324, 44}, well, 22);
    }
    line(g, 46, 476, 498, 476, C(232, 226, 216), 1);
    wstring outputSize = resolution(ow, oh);
    if (ow > width || oh > height)
      outputSize += L"   (upscaled)";
    wstring values[] = {outputSize,
                        L"",
                        to_wstring(fps) + L" FPS",
                        L"",
                        to_wstring(bitrate(0)) + L" Mbps",
                        to_wstring(bitrate(1)) + L" Mbps",
                        to_wstring(bitrate(2)) + L" Mbps"};
    for (int i = 0; i < controlCount; i++) {
      if (i == 1 || i == 3)
        continue;
      Box a = bounds(i);
      if (keyboard && focus == i && GetFocus() == panel)
        box(g, {a.x - 2, a.y - 2, a.w + 4, a.h + 4}, ink, a.h / 2 + 2);
      if (i < 7) {
        box(g, a, well, 18);
        if (blend[i] > 0)
          box(g, a, C((BYTE)(blend[i] * 255), 87, 112, 94), 18);
        if (lit[i] > 0)
          box(g, a, C((BYTE)(lit[i] * 22), 15, 46, 20), 18);
        if (pressed == i)
          box(g, a, C(30, 0, 0, 0), 18);
        txt(g, a, values[i], 14, blend[i] > .5f ? paper : sub, true, true);
        if (i == 0 || i == 2) {
          line(g, 475, a.y + 15, 480, a.y + 20, paper);
          line(g, 480, a.y + 20, 485, a.y + 15, paper);
        }
      } else if (i == cursorControl) {
        txt(g, {44, a.y, 124, a.h}, L"Cursor", 16, ink, true);
        box(g, a, well, 18);
        if (lit[i] > 0)
          box(g, a, C((BYTE)(lit[i] * 24), 40, 72, 40), 18);
        txt(g, {a.x + 14, a.y, 190, a.h}, captureCursor ? L"On" : L"Off", 14,
            ink, true);
        roundBox(g, 440, a.y + 6, 44, 24, 12,
                 captureCursor ? sage : C(123, 124, 115));
        dot(g, captureCursor ? 472 : 452, a.y + 18, 8, paper);
      } else if (i == micControl || i == systemControl) {
        bool on = i == micControl ? captureMic : captureSystem;
        box(g, a, well, 18);
        if (lit[i] > 0)
          box(g, a, C((BYTE)(lit[i] * 24), 40, 72, 40), 18);
        txt(g, {a.x + 14, a.y, 150, a.h},
            i == micControl ? L"Microphone" : L"System sound", 14, ink, true);
        roundBox(g, a.x + 165, a.y + 7, 44, 24, 12,
                 on ? sage : C(123, 124, 115));
        dot(g, a.x + (on ? 197 : 177), a.y + 19, 8, paper);
      } else if (i == 7) {
        card(g, a, 18, paper);
        if (lit[i] > 0)
          box(g, a, C((BYTE)(lit[i] * 24), 40, 72, 40), 18);
        roundBox(g, 386, 29, 8, 6, 2, sage);
        roundBox(g, 386, 31, 17, 11, 2, sage);
        roundBox(g, 388, 33, 13, 7, 1, paper);
        txt(g, {409, 16, 105, 36}, L"Recordings", 15, ink, true);
      } else {
        card(g, a, 27, active ? rust : sage);
        if (lit[i] > 0)
          box(g, a, C((BYTE)(lit[i] * 28), 0, 18, 5), 27);
        if (pressed == i)
          box(g, a, C(38, 0, 0, 0), 27);
        if (active)
          roundBox(g, 178, 558, 12, 12, 3, paper);
        else
          dot(g, 184, 564, 7, paper);
        txt(g, {197, 537, 155, 54},
            active ? (stopping ? L"Saving..." : L"Stop and save")
                   : L"Start recording",
            18, paper, true, true);
        if (keyOK) {
          roundBox(g, 460, 551, 38, 26, 10, C(38, 255, 255, 255));
          txt(g, {460, 551, 38, 26}, L"F9", 14, paper, true, true);
        }
      }
    }
    wstring estimate =
        L"About " + to_wstring(rate * 60 / 8) + L" MB per minute";
    if (!keyOK)
      estimate = L"F9 unavailable. Use the button.";
    if (!active && frames && !notice.empty())
      estimate = to_wstring(int(frames)) + L" frames   /   " +
                 to_wstring(int(skipped)) + L" missed";
    txt(g, {44, 477, 150, 39},
        !keyOK && notice.empty() ? L"SHORTCUT"
        : notice.empty()         ? L"ESTIMATED SIZE"
                                 : L"LAST RECORDING",
        12, sub, true);
    txt(g, {187, 477, 307, 39}, estimate, 14, sub, false, true);
  }
  G output(dc);
  output.DrawImage(&frame, 0, 0, px(W), px(H));
}

void worker() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  timeBeginPeriod(1);
  Failure error{};
  try {
    Engine e;
    e.run();
  } catch (Failure x) {
    error = x;
  } catch (...) {
    error.hr = E_FAIL;
  }
  timeEndPeriod(1);
  CoUninitialize();
  PostMessageW(panel, WM_APP + 1, (WPARAM)error.hr, error.line);
}
void toggle() {
  if (active) {
    stopping = true;
    return;
  }
  setup();
  SYSTEMTIME t;
  GetLocalTime(&t);
  wchar_t file[128];
  swprintf(file, 128, L"\\Clip %04d-%02d-%02d %02d-%02d-%02d-%03d.mp4", t.wYear,
           t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
  path = folder + file;
  if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
    return;
  frames = 0;
  skipped = 0;
  started = 0;
  active = true;
  stopping = false;
  setup();
  notice.clear();
  audioError = false;
  focus = 8;
  hover = -1;
  SetTimer(panel, 1, 500, nullptr);
  SetWindowTextW(panel, L"Recording  |  SwiftCap");
  InvalidateRect(panel, nullptr, FALSE);
  if (keyOK)
    ShowWindow(panel, SW_MINIMIZE);
  thread(worker).detach();
}

int hit(LPARAM l) {
  int x = MulDiv((short)LOWORD(l), 96, dpi),
      y = MulDiv((short)HIWORD(l), 96, dpi);
  for (int i = 0; i < controlCount; i++) {
    auto a = bounds(i);
    if (enabled(i) && x >= a.x && y >= a.y && x < a.x + a.w && y < a.y + a.h)
      return i;
  }
  return -1;
}
void action(int i) {
  if (!enabled(i))
    return;
  if (i == cursorControl || i == micControl || i == systemControl) {
    bool &setting = i == cursorControl ? captureCursor
                    : i == micControl  ? captureMic
                                       : captureSystem;
    setting = !setting;
    saveSettings();
    InvalidateRect(panel, nullptr, FALSE);
    return;
  }
  if (i == 8) {
    toggle();
    return;
  }
  if (i == 7) {
    ShellExecuteW(panel, L"open", folder.c_str(), nullptr, nullptr,
                  SW_SHOWNORMAL);
    return;
  }
  if (i == 0 || i == 2) {
    HMENU menu = CreatePopupMenu();
    if (!menu)
      return;
    if (i == 0) {
      for (int j = 0; j < (int)std::size(resolutions); j++) {
        const auto &preset = resolutions[j];
        wstring label =
            preset.label +
            (L"   " + resolution(preset.width ? preset.width : width,
                                 preset.height ? preset.height : height));
        if (preset.width > width || preset.height > height)
          label += L" (upscaled)";
        AppendMenuW(menu, MF_STRING | (j == resolutionIndex ? MF_CHECKED : 0),
                    j + 1, label.c_str());
      }
    } else {
      wstring label = L"Match display (" + to_wstring(refresh) + L" Hz)";
      AppendMenuW(menu, MF_STRING | (!requestedFps ? MF_CHECKED : 0), 1,
                  label.c_str());
      AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
      for (int j = 0; j < (int)std::size(frameRates); j++) {
        int target = frameRates[j];
        label = to_wstring(target) + L" FPS";
        if (target > refresh)
          label += L" (exceeds display refresh)";
        AppendMenuW(menu,
                    MF_STRING | (target > refresh ? MF_GRAYED : 0) |
                        (target == requestedFps ? MF_CHECKED : 0),
                    j + 2, label.c_str());
      }
    }
    auto area = bounds(i);
    POINT point{px(area.x), px(area.y + area.h)};
    ClientToScreen(panel, &point);
    int choice =
        TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                       point.x, point.y, 0, panel, nullptr);
    DestroyMenu(menu);
    if (!choice || active)
      return;
    if (i == 0)
      resolutionIndex = choice - 1;
    else
      requestedFps = choice == 1 ? 0 : frameRates[choice - 2];
  } else {
    quality = i - 4;
  }
  notice.clear();
  setup();
  saveSettings();
  animate();
}
LRESULT CALLBACK windowProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
  switch (msg) {
  case WM_CREATE: {
    panel = h;
    COLORREF color = RGB(248, 245, 238);
    DwmSetWindowAttribute(h, 35, &color, sizeof(color));
    keyOK = RegisterHotKey(h, 1, MOD_NOREPEAT, VK_F9);
    captureMic =
        GetPrivateProfileIntW(L"Audio", L"Microphone", 0, prefs.c_str()) != 0;
    captureSystem =
        GetPrivateProfileIntW(L"Audio", L"System", 0, prefs.c_str()) != 0;
    captureCursor =
        GetPrivateProfileIntW(L"Video", L"Cursor", 1, prefs.c_str()) != 0;
    int val = GetPrivateProfileIntW(L"Video", L"Selection", 4, prefs.c_str());
    if (val < 0 || val > 11)
      val = 4;
    resolutionIndex = clamp((int)GetPrivateProfileIntW(L"Video", L"Resolution",
                                                       val & 1, prefs.c_str()),
                            0, 4);
    requestedFps =
        clamp((int)GetPrivateProfileIntW(L"Video", L"FrameRate",
                                         val & 2 ? 30 : 60, prefs.c_str()),
              0, 1200);
    quality = clamp((int)GetPrivateProfileIntW(L"Video", L"Quality", val / 4,
                                               prefs.c_str()),
                    0, 2);
    setup();
    for (int i = 0; i < 7; i++)
      blend[i] = selected(i);
    return 0;
  }
  case WM_ERASEBKGND:
    return 1;
  case WM_PAINT: {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    paint(dc);
    EndPaint(h, &ps);
    return 0;
  }
  case WM_PRINTCLIENT:
    paint((HDC)w);
    return 0;
  case WM_MOUSEMOVE: {
    if (!tracking) {
      TRACKMOUSEEVENT e{sizeof(e), TME_LEAVE, h, 0};
      TrackMouseEvent(&e);
      tracking = true;
    }
    int i = hit(l);
    SetCursor(LoadCursorW(nullptr, i < 0 ? IDC_ARROW : IDC_HAND));
    if (hover != i) {
      hover = i;
      animate();
    }
    return 0;
  }
  case WM_SETCURSOR:
    if (LOWORD(l) == HTCLIENT && hover >= 0) {
      SetCursor(LoadCursorW(nullptr, IDC_HAND));
      return TRUE;
    }
    break;
  case WM_MOUSELEAVE:
    tracking = false;
    hover = -1;
    animate();
    return 0;
  case WM_LBUTTONDOWN:
    keyboard = false;
    SetFocus(h);
    pressed = hit(l);
    if (pressed >= 0) {
      focus = pressed;
      SetCapture(h);
    }
    InvalidateRect(h, nullptr, FALSE);
    return 0;
  case WM_LBUTTONUP: {
    int i = pressed;
    pressed = -1;
    if (GetCapture() == h)
      ReleaseCapture();
    if (i >= 0 && hit(l) == i)
      action(i);
    InvalidateRect(h, nullptr, FALSE);
    return 0;
  }
  case WM_CAPTURECHANGED:
    pressed = -1;
    InvalidateRect(h, nullptr, FALSE);
    return 0;
  case WM_KEYDOWN: {
    keyboard = true;
    if (w == VK_RETURN || w == VK_SPACE) {
      if (!(l & (1 << 30)))
        action(focus);
    } else if (w == VK_TAB || w == VK_LEFT || w == VK_RIGHT || w == VK_UP ||
               w == VK_DOWN) {
      bool back = w == VK_LEFT || w == VK_UP ||
                  (w == VK_TAB && GetKeyState(VK_SHIFT) < 0);
      for (int i = 0; i < controlCount; i++) {
        focus = (focus + (back ? controlCount - 1 : 1)) % controlCount;
        if (enabled(focus))
          break;
      }
    }
    InvalidateRect(h, nullptr, FALSE);
    return 0;
  }
  case WM_TIMER:
    if (w == 2) {
      auto now = GetTickCount64();
      float step = min(1.f, (now - lastTick) / 115.f);
      lastTick = now;
      bool moving = false;
      for (int i = 0; i < controlCount; i++) {
        auto advance = [&](float &v, float end) {
          v += clamp(end - v, -step, step);
          moving |= fabs(v - end) > 0.001f;
        };
        advance(lit[i], hover == i && enabled(i));
        advance(blend[i], i < 7 && selected(i));
      }
      if (!moving || IsIconic(h))
        KillTimer(h, 2);
    }
    if (!IsIconic(h))
      InvalidateRect(h, nullptr, FALSE);
    return 0;
  case WM_SIZE:
    if (w == SIZE_MINIMIZED)
      KillTimer(h, 1);
    else if (active)
      SetTimer(h, 1, 500, nullptr);
    return 0;
  case WM_HOTKEY:
    if (!stopping)
      toggle();
    return 0;
  case WM_DISPLAYCHANGE:
    if (!active) {
      setup();
      animate();
    }
    return 0;
  case WM_APP + 1: {
    active = false;
    stopping = false;
    KillTimer(h, 1);
    setup();
    SetWindowTextW(h, L"SwiftCap");
    if (closing) {
      DestroyWindow(h);
      return 0;
    }
    ShowWindow(h, SW_RESTORE);
    if (FAILED((HRESULT)w) || !frames) {
      notice = L"CAPTURE INTERRUPTED";
      wchar_t buf[400];
      swprintf(buf, 400,
               L"Capture stopped (0x%08X, step %d). Check free space and keep "
               L"the display unlocked. Try a lower resolution or frame rate if "
               L"encoding fails. For GPU errors select Power saving "
               L"(Intel) for SwiftCap in Windows Graphics settings.",
               (unsigned)w, (int)l);
      MessageBoxW(
          h,
          audioError
              ? L"Audio capture stopped. Check your default input and output "
                L"devices. For microphone recording, allow desktop apps to "
                L"access your mic in Windows Privacy settings."
              : buf,
          L"SwiftCap", MB_ICONWARNING);
    } else
      notice = L"CLIP SAVED";
    animate();
    return 0;
  }
  case WM_CLOSE:
    if (active) {
      closing = true;
      stopping = true;
      return 0;
    }
    DestroyWindow(h);
    return 0;
  case WM_DESTROY:
    UnregisterHotKey(h, 1);
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(h, msg, w, l);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR args, int show) {
  SetProcessDPIAware();
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(MFStartup(MF_VERSION))) {
    MessageBoxW(nullptr, L"Windows Media Foundation is required.", L"SwiftCap",
                MB_ICONERROR);
    return 1;
  }
  if (wstring(args) == L"--checkAudioDevices") {
    captureMic = captureSystem = true;
    try {
      AudioTrack audio;
      audio.openDevices();
    } catch (Failure error) {
      return error.line;
    }
    MFShutdown();
    CoUninitialize();
    return 0;
  }
  if (wstring(args).find(L"--benchmark") == 0) {
    if (wstring(args) == L"--benchmark4k" ||
        wstring(args) == L"--benchmark4k30") {
      resolutionIndex = 4;
      if (wstring(args) == L"--benchmark4k30")
        requestedFps = 30;
    }
    if (wstring(args) == L"--benchmark720") {
      resolutionIndex = 1;
      quality = 0;
    }
    bench = true;
    benchAudio = wstring(args) == L"--benchmarkAudio";
    captureSystem = wstring(args) == L"--benchmarkLoopback";
    benchCursor = wstring(args) == L"--benchmarkCursor" ||
                  wstring(args) == L"--benchmarkCursorOff";
    captureCursor = wstring(args) != L"--benchmarkCursorOff";
    setup();
    path = L"SwiftCap-test.mp4";
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
      return 2;
    timeBeginPeriod(1);
    try {
      Engine e;
      e.run();
    } catch (Failure err) {
      return err.line;
    }
    timeEndPeriod(1);
    MFShutdown();
    CoUninitialize();
    return skipped.load();
  }
  PWSTR videos = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_CREATE, nullptr,
                                  &videos)))
    return 1;
  folder = wstring(videos) + L"\\SwiftCap";
  CoTaskMemFree(videos);
  if (!CreateDirectoryW(folder.c_str(), nullptr) &&
      GetLastError() != ERROR_ALREADY_EXISTS) {
    MessageBoxW(nullptr, L"Cannot create the SwiftCap folder in Videos.",
                L"SwiftCap", MB_ICONERROR);
    return 1;
  }

  dpi = GetDpiForSystem();
  RECT workArea{};
  if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0))
    dpi = min(dpi,
              max(72, MulDiv(workArea.bottom - workArea.top - 10, 96, H + 42)));
  PWSTR local = nullptr;
  if (SUCCEEDED(
          SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
    prefs = wstring(local) + L"\\SwiftCap";
    CoTaskMemFree(local);
    CreateDirectoryW(prefs.c_str(), nullptr);
    prefs += L"\\settings.ini";
  }
  Gdiplus::GdiplusStartupInput params;
  ULONG_PTR token;
  if (Gdiplus::GdiplusStartup(&token, &params, nullptr) != Gdiplus::Ok)
    return 1;
  HRSRC logoResource =
      FindResourceW(instance, MAKEINTRESOURCEW(102), RT_RCDATA);
  if (logoResource) {
    HGLOBAL bytes = LoadResource(instance, logoResource);
    ComPtr<IStream> stream;
    stream.Attach(
        SHCreateMemStream(static_cast<const BYTE *>(LockResource(bytes)),
                          SizeofResource(instance, logoResource)));
    if (stream) {
      Gdiplus::Bitmap source(stream.Get());
      if (source.GetLastStatus() == Gdiplus::Ok) {
        headerLogo = new Gdiplus::Bitmap(px(38), px(38), PixelFormat32bppPARGB);
        Gdiplus::Graphics raster(headerLogo);
        raster.Clear(Gdiplus::Color(0, 0, 0, 0));
        raster.SetInterpolationMode(
            Gdiplus::InterpolationModeHighQualityBicubic);
        raster.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        raster.DrawImage(&source, 0, 0, px(38), px(38));
      }
    }
  }
  WNDCLASSW wc{};
  wc.hInstance = instance;
  wc.lpszClassName = L"SwiftCapPanel";
  wc.lpfnWndProc = windowProc;
  wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  RegisterClassW(&wc);
  DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
  RECT r{0, 0, px(W), px(H)};
  AdjustWindowRect(&r, style, FALSE);
  HWND h = CreateWindowW(wc.lpszClassName, L"SwiftCap", style, CW_USEDEFAULT,
                         CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                         nullptr, nullptr, instance, nullptr);
  if (!h)
    return 1;
  ShowWindow(h, show);
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  delete headerLogo;
  headerLogo = nullptr;
  Gdiplus::GdiplusShutdown(token);
  MFShutdown();
  CoUninitialize();
  return 0;
}

