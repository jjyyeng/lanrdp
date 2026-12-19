#include "host/ScreenCapturer.h"

#include "host/Nv12Converter.h"

#include <d3d11.h>
#include <dxgi1_2.h>

#include <cstring>
#include <vector>

namespace lanrdp {

namespace {

void setError(QString *error, const QString &text, HRESULT hr = S_OK)
{
    if (!error)
        return;
    if (hr == S_OK) {
        *error = text;
    } else {
        *error = QStringLiteral("%1 (HRESULT=0x%2)")
                     .arg(text)
                     .arg(static_cast<quint32>(hr), 8, 16, QLatin1Char('0'));
    }
}

const char *hrName(HRESULT hr)
{
    switch (hr) {
    case DXGI_ERROR_UNSUPPORTED:              return "DXGI_ERROR_UNSUPPORTED";
    case DXGI_ERROR_NOT_CURRENTLY_AVAILABLE:  return "DXGI_ERROR_NOT_CURRENTLY_AVAILABLE";
    case DXGI_ERROR_ACCESS_LOST:              return "DXGI_ERROR_ACCESS_LOST";
    case DXGI_ERROR_DEVICE_REMOVED:           return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET:             return "DXGI_ERROR_DEVICE_RESET";
    case E_ACCESSDENIED:                      return "E_ACCESSDENIED";
    default:                                  return "unexpected error";
    }
}

// 这些错误表示「复制对象或设备已经没了」，重建是唯一出路。
bool isRecoverableLoss(HRESULT hr)
{
    return hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED
           || hr == DXGI_ERROR_DEVICE_RESET;
}

// 格式名（只为把错误写成「人话」，让用户知道该关什么）。
const char *formatName(unsigned int fmt)
{
    switch (fmt) {
    case static_cast<unsigned int>(DXGI_FORMAT_B8G8R8A8_UNORM):     return "B8G8R8A8_UNORM";
    case static_cast<unsigned int>(DXGI_FORMAT_R10G10B10A2_UNORM):  return "R10G10B10A2_UNORM";
    case static_cast<unsigned int>(DXGI_FORMAT_R16G16B16A16_FLOAT): return "R16G16B16A16_FLOAT";
    default:                                                       return "未知格式";
    }
}

// 不支持时统一给这条：说清「是什么格式」+「怎么办」。HDR 是唯一现实成因
// （桌面复制会给出该显示器的当前模式格式）。
QString unsupportedFormatMessage(unsigned int fmt)
{
    return QStringLiteral("不支持的桌面格式 %1：请在 Windows 显示设置里关闭 HDR 后重试")
        .arg(QString::fromLatin1(formatName(fmt)));
}

// 一块候选输出（枚举结果）。**每条各自持有一份 adapter / output 引用** ——
// 同一张显卡上的两块屏会共享 adapter 指针，共用一份引用时「释放未选中的」
// 就会把选中那条手里的 adapter 一起放掉。
struct OutputEntry
{
    IDXGIAdapter1 *adapter = nullptr;
    IDXGIOutput   *output  = nullptr;
    RECT           rect{};
    bool           primary = false;
    QString        adapterName;
    QString        outputName;
};

// Win32 主显示器的桌面矩形（取不到时返回全零，调用方按「没有主屏」处理）。
RECT primaryMonitorRect()
{
    RECT     primary{};
    POINT    origin{0, 0};
    HMONITOR monitor = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(MONITORINFO);
    if (monitor && GetMonitorInfoW(monitor, &mi))
        primary = mi.rcMonitor;
    return primary;
}

bool sameRect(const RECT &a, const RECT &b)
{
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// **唯一**的输出来源：`enumerateOutputs()`（界面上「屏 1/2」的含义）与
// `init()`（真正抓哪块）都从这里取，顺序天然一致。
//
// 过滤条件 = 非软件适配器 + AttachedToDesktop：休眠 / 被禁用 / 虚拟显示器的空输出
// 不进列表，否则界面上会多出一项点开就黑屏的「屏 3」。
QVector<OutputEntry> collectOutputs(IDXGIFactory1 *factory, const RECT &primary)
{
    QVector<OutputEntry> entries;
    const bool           hasPrimary = primary.right > primary.left;

    for (UINT ai = 0;; ++ai) {
        IDXGIAdapter1 *adapter = nullptr;
        // 只与 DXGI_ERROR_NOT_FOUND 比较是不够的：其它失败（如 E_ACCESSDENIED）
        // 会把 adapter 留成 nullptr，紧接着的 GetDesc1 就是空指针解引用。
        const HRESULT ah = factory->EnumAdapters1(ai, &adapter);
        if (FAILED(ah) || adapter == nullptr)
            break;

        DXGI_ADAPTER_DESC1 adapterDesc{};
        if (FAILED(adapter->GetDesc1(&adapterDesc))) {
            adapter->Release();
            continue;   // 这个适配器读不出描述（驱动异常），跳过而不是崩
        }
        if ((adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            adapter->Release();
            continue;   // 软件适配器（远程桌面 / 虚拟屏）不参与
        }
        const QString adapterName = QString::fromWCharArray(adapterDesc.Description);

        for (UINT oi = 0;; ++oi) {
            IDXGIOutput *output = nullptr;
            // 同上：非 NOT_FOUND 的失败也会留下空指针。
            const HRESULT oh = adapter->EnumOutputs(oi, &output);
            if (FAILED(oh) || output == nullptr)
                break;

            DXGI_OUTPUT_DESC outputDesc{};
            if (FAILED(output->GetDesc(&outputDesc)) || !outputDesc.AttachedToDesktop) {
                output->Release();
                continue;   // 读不出描述 / 未附着桌面的输出，跳过
            }

            OutputEntry entry;
            entry.adapter     = adapter;
            entry.output      = output;
            entry.rect        = outputDesc.DesktopCoordinates;
            entry.primary     = hasPrimary && sameRect(entry.rect, primary);
            entry.adapterName = adapterName;
            entry.outputName  = QString::fromWCharArray(outputDesc.DeviceName);
            entries.append(entry);

            // 这条把枚举引用转交给了 entry，给下一条补一份。
            adapter->AddRef();
        }

        adapter->Release();   // 归还本次枚举的引用
    }
    return entries;
}

void releaseEntries(QVector<OutputEntry> &entries, int keepIndex = -1)
{
    for (int i = 0; i < entries.size(); ++i) {
        if (i == keepIndex)
            continue;
        if (entries[i].output)
            entries[i].output->Release();
        if (entries[i].adapter)
            entries[i].adapter->Release();
        entries[i].output  = nullptr;
        entries[i].adapter = nullptr;
    }
}

// 光标坐标 -> 归一化到被抓显示器（0..65535）。按「像素 / 尺寸」比例映射，
// 与光标尺寸的归一化同一条公式（控制端据此可等比还原位置与大小）。
// 指针可以探出屏幕边缘（左上角为负），这里钳到 [0, 65535]。
quint16 normalizeCursorAxis(int pixel, int extent)
{
    if (extent <= 1)
        return 0;
    qint64 scaled = (static_cast<qint64>(pixel) * 65535 + extent / 2) / extent;
    if (scaled < 0)
        scaled = 0;
    if (scaled > 65535)
        scaled = 65535;
    return static_cast<quint16>(scaled);
}

// 光标形状像素尺寸 -> 归一化显示尺寸（1..65535，不能折算成 0）。
quint16 normalizeCursorExtent(int pixels, int extent)
{
    if (extent <= 0 || pixels <= 0)
        return 0;
    qint64 scaled = (static_cast<qint64>(pixels) * 65535 + extent / 2) / extent;
    if (scaled < 1)
        scaled = 1;
    if (scaled > 65535)
        scaled = 65535;
    return static_cast<quint16>(scaled);
}

} // namespace

QImage decodeDxgiPointerShape(quint32 type, quint32 width, quint32 height, quint32 pitch,
                              const QByteArray &pixels)
{
    // DXGI_OUTDUPL_POINTER_SHAPE_TYPE 的值（枚举里跳过了 3）。
    constexpr quint32 kShapeMonochrome = 1;
    constexpr quint32 kShapeColor      = 2;
    constexpr quint32 kShapeMaskedColor = 4;

    if (width == 0 || height == 0 || width > kCursorMaxDimension || height > kCursorMaxDimension)
        return QImage();
    if (pitch == 0)
        return QImage();

    const auto *data = reinterpret_cast<const uchar *>(pixels.constData());
    const qsizetype size = pixels.size();

    // 单色光标：缓冲区是 AND 掩码 Height 行 + XOR 掩码 Height 行（各 Pitch 行距）。
    // 长度必须真的够 2×Height 行 —— 不足就是截断，不能拿「半张形状」硬解。
    const quint32 outHeight = height;
    if (type == kShapeMonochrome) {
        if (quint64(pitch) * 8 < width)
            return QImage();
        if (qsizetype(pitch) * qsizetype(height) * 2 > size)
            return QImage();
    } else if (type == kShapeColor || type == kShapeMaskedColor) {
        if (pitch < width * 4)
            return QImage();
        // 用除法防 pitch*height 溢出；同时要求每行都在缓冲区内。
        if (qsizetype(pitch) > size / qsizetype(height))
            return QImage();
    } else {
        return QImage();
    }

    QImage image(static_cast<int>(width), static_cast<int>(outHeight),
                 QImage::Format_ARGB32_Premultiplied);
    if (image.isNull())
        return QImage();

    // 写预乘像素：ARGB 字（小端内存序 B,G,R,A 与 Format_ARGB32_Premultiplied 一致）。
    const auto put = [&image](int x, int y, int r, int g, int b, int a) {
        quint32 *line = reinterpret_cast<quint32 *>(image.scanLine(y));
        line[x] = (quint32(a) << 24) | (quint32(r) << 16) | (quint32(g) << 8) | quint32(b);
    };

    if (type == kShapeMonochrome) {
        for (quint32 y = 0; y < outHeight; ++y) {
            const uchar *andRow = data + qsizetype(y) * pitch;
            const uchar *xorRow = data + qsizetype(outHeight + y) * pitch;
            for (quint32 x = 0; x < width; ++x) {
                const bool andBit = ((andRow[x / 8] >> (7 - (x % 8))) & 1u) != 0;
                const bool xorBit = ((xorRow[x / 8] >> (7 - (x % 8))) & 1u) != 0;
                if (andBit && !xorBit)
                    put(int(x), int(y), 0, 0, 0, 0);            // 透出桌面
                else if (!andBit && !xorBit)
                    put(int(x), int(y), 0, 0, 0, 255);          // 纯黑
                else if (!andBit && xorBit)
                    put(int(x), int(y), 255, 255, 255, 255);    // 纯白
                else
                    put(int(x), int(y), 0, 0, 0, 255);          // 反色：近似为不透明黑
            }
        }
        return image;
    }

    for (quint32 y = 0; y < outHeight; ++y) {
        for (quint32 x = 0; x < width; ++x) {
            // 32bpp DIB：内存顺序 B,G,R,A。
            const uchar *p = data + qsizetype(y) * pitch + qsizetype(x) * 4;
            const int    a = p[3];
            if (type == kShapeColor) {
                // 直通 alpha（非预乘）：按 alpha 预乘成 QImage 期望的格式。
                if (a == 0)
                    put(int(x), int(y), 0, 0, 0, 0);
                else
                    put(int(x), int(y), p[2] * a / 255, p[1] * a / 255, p[0] * a / 255, a);
            } else {
                // MASKED_COLOR：alpha 位是掩码（只允许 0 / 0xFF）。
                //   0    = RGB 覆盖屏幕（不透明）
                //   0xFF = 与屏幕像素异或；RGB 全 0 时异或等于不改 -> 透明，
                //          RGB 非 0 是反色（近似为不透明黑）。
                if (a < 0x80)
                    put(int(x), int(y), p[2], p[1], p[0], 255);
                else if (p[0] == 0 && p[1] == 0 && p[2] == 0)
                    put(int(x), int(y), 0, 0, 0, 0);
                else
                    put(int(x), int(y), 0, 0, 0, 255);
            }
        }
    }
    return image;
}

PointerUpdate resolvePointerUpdate(bool dxgiVisible, int dxgiX, int dxgiY,
                                   bool screenPosValid, int screenX, int screenY,
                                   const QRect &monitorRect, int width, int height,
                                   int hotspotX, int hotspotY)
{
    PointerUpdate update;
    if (dxgiVisible) {
        update.visible = true;
        update.nx      = normalizeCursorAxis(dxgiX, width);
        update.ny      = normalizeCursorAxis(dxgiY, height);
        return update;
    }
    // Visible=false：DXGI 的 Position 不可用，查真实光标位置。仍在被抓屏内
    // （被系统「打字时隐藏指针」等隐藏）就保持可见 —— 否则每次键入瞬间控制端
    // 的远端光标都会消失、退回本机指针。只有真的移出本屏才回报不可见。
    if (!screenPosValid || width <= 0 || height <= 0)
        return update;
    const int localX = screenX - monitorRect.left();
    const int localY = screenY - monitorRect.top();
    if (localX < 0 || localX >= width || localY < 0 || localY >= height)
        return update;
    update.visible = true;
    // 协议的位置是形状左上角；GetCursorPos 给的是热点，要减去热点（可为负，被钳到 0）。
    update.nx      = normalizeCursorAxis(localX - hotspotX, width);
    update.ny      = normalizeCursorAxis(localY - hotspotY, height);
    return update;
}

QVector<MonitorInfo> ScreenCapturer::enumerateOutputs()
{
    QVector<MonitorInfo> monitors;

    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, reinterpret_cast<void **>(&factory)))
        || factory == nullptr)
        return monitors;

    QVector<OutputEntry> entries = collectOutputs(factory, primaryMonitorRect());
    factory->Release();

    monitors.reserve(entries.size());
    for (int i = 0; i < entries.size(); ++i) {
        MonitorInfo info;
        info.index = i;
        info.rect  = QRect(static_cast<int>(entries.at(i).rect.left),
                          static_cast<int>(entries.at(i).rect.top),
                          static_cast<int>(entries.at(i).rect.right - entries.at(i).rect.left),
                          static_cast<int>(entries.at(i).rect.bottom - entries.at(i).rect.top));
        info.isPrimary = entries.at(i).primary;
        info.name      = entries.at(i).outputName;
        monitors.append(info);
    }

    releaseEntries(entries);
    return monitors;
}

bool ScreenCapturer::isSupportedFormat(unsigned int dxgiFormat)
{
    return dxgiFormat == static_cast<unsigned int>(DXGI_FORMAT_B8G8R8A8_UNORM);
}

ScreenCapturer::ScreenCapturer() = default;

ScreenCapturer::~ScreenCapturer()
{
    shutdown();
}

bool ScreenCapturer::init(QString *error, bool *recoverable, int preferredOutputIndex)
{
    shutdown();
    // 默认「真错」；只有明确属于「等会儿可能行」的分支才置 true。
    if (recoverable)
        *recoverable = false;

    // ---- 1. DXGI 工厂 ----
    IDXGIFactory1 *factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(IID_IDXGIFactory1, reinterpret_cast<void **>(&factory));
    if (FAILED(hr)) {
        setError(error, QStringLiteral("CreateDXGIFactory1 失败"), hr);
        return false;
    }

    // ---- 2. 选输出 ----
    // 机器上常存在虚拟显示适配器（ToDesk / Honor / Microsoft Remote Display 等），
    // 盲取第一个输出可能抓到虚拟屏或黑屏，因此以 Win32 的主显示器坐标为准。
    QVector<OutputEntry> outputs = collectOutputs(factory, primaryMonitorRect());
    factory->Release();

    if (outputs.isEmpty()) {
        setError(error, QStringLiteral("未找到可用的显示输出（显卡/显示器不可用）"));
        return false;
    }

    // 选择顺序：显式指定的 index → 主屏 → 第一个。
    // 指定的 index 越界（那块屏被拔掉 / 枚举顺序变了）时**回落**而不是报错：
    // 切屏失败不该让整条链路黑屏，真实选中的 index 由 outputIndex() 报出去。
    int chosen = -1;
    if (preferredOutputIndex >= 0 && preferredOutputIndex < outputs.size()) {
        chosen = preferredOutputIndex;
    } else {
        for (int i = 0; i < outputs.size(); ++i) {
            if (outputs.at(i).primary) {
                chosen = i;
                break;
            }
        }
        if (chosen < 0)
            chosen = 0;
    }

    IDXGIAdapter1 *adapter     = outputs.at(chosen).adapter;
    IDXGIOutput   *output      = outputs.at(chosen).output;
    const QString  adapterName = outputs.at(chosen).adapterName;
    const QString  outputName  = outputs.at(chosen).outputName;
    const RECT     outputRect  = outputs.at(chosen).rect;
    outputIndex_ = chosen;

    // 未选中的条目必须把引用还回去；选中那条的两份引用转交给本对象
    //（后面各失败路径与 shutdown() 会释放它们）。
    releaseEntries(outputs, chosen);


    deviceInfo_ = QStringLiteral("%1 | %2 [%3,%4 %5x%6]")
                      .arg(adapterName,
                           outputName)
                      .arg(outputRect.left)
                      .arg(outputRect.top)
                      .arg(static_cast<int>(outputRect.right - outputRect.left))
                      .arg(static_cast<int>(outputRect.bottom - outputRect.top));

    // ---- 3. D3D11 设备（必须建在拥有该输出的适配器上）----
    D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL        got = {};
    hr = D3D11CreateDevice(adapter,
                           D3D_DRIVER_TYPE_UNKNOWN,
                           nullptr,
                           0,
                           levels,
                           static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
                           D3D11_SDK_VERSION,
                           &device_,
                           &got,
                           &context_);
    adapter->Release();
    if (FAILED(hr)) {
        output->Release();
        setError(error, QStringLiteral("D3D11CreateDevice 失败"), hr);
        shutdown();
        return false;
    }

    // ---- 4. 桌面复制器 ----
    IDXGIOutput1 *output1 = nullptr;
    hr = output->QueryInterface(IID_IDXGIOutput1, reinterpret_cast<void **>(&output1));
    output->Release();
    if (FAILED(hr)) {
        setError(error, QStringLiteral("获取 IDXGIOutput1 失败（系统需 Windows 8+）"), hr);
        shutdown();
        return false;
    }

    hr = output1->DuplicateOutput(device_, &duplication_);
    output1->Release();
    if (FAILED(hr)) {
        setError(error,
                 QStringLiteral("DuplicateOutput 失败：%1（锁屏 / 无登录会话 / 已被其他程序占用）")
                     .arg(QString::fromLatin1(hrName(hr))),
                 hr);
        shutdown();
        // 「现在不行、等会儿可能行」：启动时正锁屏、或显示输出被 ToDesk / 向日葵
        // 等远控软件独占。这类失败与运行中 ACCESS_LOST 同源 —— 桌面回来后能好，
        // 所以标记为可恢复，让调用方限频重试而不是彻底停流。
        // ⚠️ 必须是白名单：别的错误（尤其 DXGI_ERROR_UNSUPPORTED —— 适配器压根不支持
        // 桌面复制）重试多少次都是同一个结果，标成可恢复只会让调用方在重建里空转。
        if (recoverable
            && (hr == E_ACCESSDENIED || hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE
                || hr == DXGI_ERROR_SESSION_DISCONNECTED))
            *recoverable = true;
        return false;
    }

    DXGI_OUTDUPL_DESC dupDesc{};
    duplication_->GetDesc(&dupDesc);

    // 格式白名单。下游按「每像素 4 字节 BGRA」解读画面，别的格式必须**在这里就报错** ——
    // 开 HDR 后 ModeDesc.Format 会是 R10G10B10A2_UNORM（错色）甚至
    // R16G16B16A16_FLOAT（行距翻倍 ⇒ 错行），而全程每一步都「成功」，日志干净，
    // 最后只表现为「画面颜色不对」这种最难定位的故障。
    if (!isSupportedFormat(static_cast<unsigned int>(dupDesc.ModeDesc.Format))) {
        setError(error, unsupportedFormatMessage(static_cast<unsigned int>(dupDesc.ModeDesc.Format)));
        shutdown();
        return false;
    }

    width_  = static_cast<int>(dupDesc.ModeDesc.Width);
    height_ = static_cast<int>(dupDesc.ModeDesc.Height);

    // 记录被抓显示器在屏幕坐标系中的位置：注入端据此把归一化坐标还原到正确的屏上。
    monitorRect_ = QRect(static_cast<int>(outputRect.left),
                         static_cast<int>(outputRect.top),
                         width_,
                         height_);

    ready_  = true;
    return true;
}

void ScreenCapturer::shutdown()
{
    // 显卡转换器持有这个设备的纹理与视图，设备一放它们全失效 ⇒ 必须先清。
    if (nv12_)
        nv12_->reset();

    if (staging_) {
        staging_->Release();
        staging_ = nullptr;
    }
    stagingW_ = stagingH_ = 0;

    if (duplication_) {
        duplication_->Release();
        duplication_ = nullptr;
    }
    if (context_) {
        context_->Release();
        context_ = nullptr;
    }
    if (device_) {
        device_->Release();
        device_ = nullptr;
    }
    ready_  = false;
    width_  = 0;
    height_ = 0;
    outputIndex_ = -1;
    monitorRect_ = QRect();

    // 光标状态跟着复制会话一起作废：重建后要重新等鼠标更新与形状。
    cursorValid_    = false;
    cursorVisible_  = false;
    cursorNx_       = 0;
    cursorNy_       = 0;
    cursorShapeSet_ = false;
    cursorShapeRev_ = 0;
    cursorShape_    = CursorShape();
    cursorHotX_     = 0;
    cursorHotY_     = 0;
}

// 拿到一帧的 BGRA 纹理（已通过格式校验）。成功时调用方必须：
//   texture->Release(); duplication_->ReleaseFrame();
// 这两步**由调用方**做，是因为不同下游（QImage / NV12）要在不同时机放帧。
CaptureStatus ScreenCapturer::acquireTexture(int timeoutMs, QString *error,
                                            ID3D11Texture2D **outTexture, int *outWidth,
                                            int *outHeight)
{
    if (!outTexture)
        return CaptureStatus::Failed;
    *outTexture = nullptr;

    DXGI_OUTDUPL_FRAME_INFO info{};
    IDXGIResource         *resource = nullptr;
    HRESULT                hr = duplication_->AcquireNextFrame(static_cast<UINT>(timeoutMs), &info, &resource);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT)
        return CaptureStatus::NoNewFrame;

    // 复制对象 / 设备失效 —— **先自我作废，再报状态**。
    // · 旧实现在这里只 setError 就 return，ready_ 仍是 true、duplication_ 还是那个死指针
    // ⇒ 调用方（ScreenStreamer）既不会重建，capturedRect() 还会一直返回**过期几何**，
    // 键鼠注入持续打向旧显示器。
    // · shutdown() 会把 ready_ 置 false 并清掉 monitorRect_，让 isReady()/monitorRect()
    // 对外说实话；重建由调用方负责（init() 本身先 shutdown()，重试是安全的）。
    if (isRecoverableLoss(hr)) {
        setError(error,
                 QStringLiteral("桌面复制已失效（会话切换 / 分辨率变化 / 设备重置）：%1，需重新初始化")
                     .arg(QString::fromLatin1(hrName(hr))),
                 hr);
        shutdown();
        return CaptureStatus::RecoverableLost;
    }

    if (FAILED(hr)) {
        setError(error, QStringLiteral("AcquireNextFrame 失败"), hr);
        return CaptureStatus::Failed;
    }

    // ---- 远端光标（指针旁路）----
    // 桌面复制位图**不含**鼠标指针；指针的位置 / 形状只能从帧信息与
    // GetFramePointerShape 单独取，而且必须在 ReleaseFrame 之前取。
    // · LastMouseUpdateTime != 0 才带指针更新 —— 其余帧 PointerPosition 全 0，
    //   无脑采信会让光标在静止时跳到左上角，所以状态持久化在本对象里。
    // · PointerShapeBufferSize > 0 才代表形状变了；但刚建立复制会话时形状可能
    //   晚几帧才给出来 —— 没拿到形状前每帧主动探一次（失败不致命，下一帧再试）。
    POINT screenPoint{};
    const bool haveScreenPos = ::GetCursorPos(&screenPoint) != FALSE;
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        cursorValid_ = true;
        const PointerUpdate update = resolvePointerUpdate(
            info.PointerPosition.Visible != FALSE,
            static_cast<int>(info.PointerPosition.Position.x),
            static_cast<int>(info.PointerPosition.Position.y),
            haveScreenPos, static_cast<int>(screenPoint.x), static_cast<int>(screenPoint.y),
            monitorRect_, width_, height_, cursorHotX_, cursorHotY_);
        cursorVisible_ = update.visible;
        if (update.visible) {
            cursorNx_ = update.nx;
            cursorNy_ = update.ny;
        }
    } else if (cursorValid_ && haveScreenPos) {
        // 画面帧没带 DXGI 指针更新：拖动窗口时系统 / 驱动常把指针直接合成进桌面画面，
        // 不再单独给指针更新；若一直等更新，控制端光标会停在按下的位置（残影），
        // 而画面里的指针已随窗口走了。这里用系统光标位置刷新，保证两处一致。
        const PointerUpdate update = resolvePointerUpdate(
            false, 0, 0, true, static_cast<int>(screenPoint.x), static_cast<int>(screenPoint.y),
            monitorRect_, width_, height_, cursorHotX_, cursorHotY_);
        cursorVisible_ = update.visible;
        if (update.visible) {
            cursorNx_ = update.nx;
            cursorNy_ = update.ny;
        }
    }
    if (info.PointerShapeBufferSize > 0 || !cursorShapeSet_) {
        UINT bufferSize = info.PointerShapeBufferSize > 0 ? info.PointerShapeBufferSize : 64u * 1024u;
        std::vector<uchar> buffer(bufferSize);
        DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
        UINT    shapeBytes = 0;
        HRESULT shapeHr    = duplication_->GetFramePointerShape(bufferSize, buffer.data(),
                                                                &shapeBytes, &shapeInfo);
        if (shapeHr == DXGI_ERROR_MORE_DATA && shapeBytes > bufferSize) {
            buffer.resize(shapeBytes);
            bufferSize = shapeBytes;
            shapeHr    = duplication_->GetFramePointerShape(bufferSize, buffer.data(),
                                                            &shapeBytes, &shapeInfo);
        }
        if (SUCCEEDED(shapeHr) && shapeBytes > 0 && shapeBytes <= bufferSize) {
            const QImage decoded = decodeDxgiPointerShape(
                shapeInfo.Type, shapeInfo.Width, shapeInfo.Height, shapeInfo.Pitch,
                QByteArray(reinterpret_cast<const char *>(buffer.data()), qsizetype(shapeBytes)));
            if (!decoded.isNull()) {
                cursorHotX_ = static_cast<int>(shapeInfo.HotSpot.x);
                cursorHotY_ = static_cast<int>(shapeInfo.HotSpot.y);
                CursorShape shape;
                shape.width  = static_cast<quint16>(decoded.width());
                shape.height = static_cast<quint16>(decoded.height());
                shape.normW  = normalizeCursorExtent(decoded.width(), width_);
                shape.normH  = normalizeCursorExtent(decoded.height(), height_);
                const int rowBytes = decoded.width() * 4;
                shape.pixels.resize(qsizetype(rowBytes) * decoded.height());
                for (int y = 0; y < decoded.height(); ++y)
                    std::memcpy(shape.pixels.data() + qsizetype(y) * rowBytes,
                                decoded.scanLine(y), static_cast<size_t>(rowBytes));

                const bool changed = !cursorShapeSet_ || shape.width != cursorShape_.width
                                     || shape.height != cursorShape_.height
                                     || shape.normW != cursorShape_.normW
                                     || shape.normH != cursorShape_.normH
                                     || shape.pixels != cursorShape_.pixels;
                if (changed) {
                    cursorShape_    = shape;
                    cursorShapeSet_ = true;
                    ++cursorShapeRev_;
                }
            }
        }
    }

    ID3D11Texture2D *texture = nullptr;
    hr = resource->QueryInterface(IID_ID3D11Texture2D, reinterpret_cast<void **>(&texture));
    resource->Release();
    if (FAILED(hr)) {
        duplication_->ReleaseFrame();
        setError(error, QStringLiteral("拿到的资源不是 ID3D11Texture2D"), hr);
        return CaptureStatus::Failed;
    }

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);

    // 逐帧再查一次：会话中途打开 HDR 时 ModeDesc 会在**不重建复制器**的情况下变，
    // 只查 init 那次会漏掉。
    if (!isSupportedFormat(static_cast<unsigned int>(desc.Format))) {
        texture->Release();
        duplication_->ReleaseFrame();
        setError(error, unsupportedFormatMessage(static_cast<unsigned int>(desc.Format)));
        return CaptureStatus::Failed;
    }

    *outTexture = texture;
    if (outWidth)
        *outWidth = static_cast<int>(desc.Width);
    if (outHeight)
        *outHeight = static_cast<int>(desc.Height);
    return CaptureStatus::Ok;
}

// 暂存纹理（CPU 可读），尺寸变化时重建。CPU 路径与「NV12 自检的参考帧」共用这一张。
bool ScreenCapturer::ensureStaging(int width, int height, QString *error)
{
    if (staging_ && stagingW_ == width && stagingH_ == height)
        return true;

    if (staging_) {
        staging_->Release();
        staging_ = nullptr;
    }

    D3D11_TEXTURE2D_DESC sd{};
    sd.Width            = static_cast<UINT>(width);
    sd.Height           = static_cast<UINT>(height);
    sd.MipLevels        = 1;
    sd.ArraySize        = 1;
    sd.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage            = D3D11_USAGE_STAGING;
    sd.BindFlags        = 0;
    sd.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;

    const HRESULT hr = device_->CreateTexture2D(&sd, nullptr, &staging_);
    if (FAILED(hr)) {
        staging_ = nullptr;
        setError(error, QStringLiteral("创建暂存纹理失败"), hr);
        return false;
    }
    stagingW_ = width;
    stagingH_ = height;
    return true;
}

CaptureStatus ScreenCapturer::capture(QImage *out, int timeoutMs, QString *error)
{
    if (!out)
        return CaptureStatus::Failed;

    if (!ready_ || !duplication_) {
        setError(error, QStringLiteral("抓屏器未初始化"));
        return CaptureStatus::Failed;
    }

    ID3D11Texture2D *texture = nullptr;
    int              w       = 0;
    int              h       = 0;
    const CaptureStatus status = acquireTexture(timeoutMs, error, &texture, &w, &h);
    if (status != CaptureStatus::Ok)
        return status;

    if (!ensureStaging(w, h, error)) {
        texture->Release();
        duplication_->ReleaseFrame();
        return CaptureStatus::Failed;
    }

    // GPU 拷贝到暂存纹理，随后立即释放帧
    context_->CopyResource(staging_, texture);
    texture->Release();
    duplication_->ReleaseFrame();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT                  hr = context_->Map(staging_, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        setError(error, QStringLiteral("映射暂存纹理失败"), hr);
        return CaptureStatus::Failed;
    }

    const int rowBytes = w * 4;

    QImage image(w, h, QImage::Format_ARGB32);
    // 构造失败（内存压力 / 尺寸被 Qt 拒绝）时 image 为 null，scanLine() 返回空指针 ⇒ memcpy 崩。
    // 这里必须**先 Unmap 再返回**，否则暂存纹理一直映射着，后续 Map 会失败。
    if (image.isNull()) {
        context_->Unmap(staging_, 0);
        setError(error, QStringLiteral("分配画面缓冲失败（内存不足）"));
        return CaptureStatus::Failed;
    }

    const auto *src = static_cast<const uchar *>(mapped.pData);
    for (int y = 0; y < h; ++y) {
        std::memcpy(image.scanLine(y), src + static_cast<qsizetype>(y) * mapped.RowPitch, rowBytes);
    }

    context_->Unmap(staging_, 0);

    *out = image;
    return CaptureStatus::Ok;
}

// 抓一帧并直接产出**紧凑 NV12**，跳过 QImage 这个中间形态。
//
// 旧路径在 4K 下的实测分解（打点数据，2026-11-21）：capture 12~14 ms
// （其中 33 MB 的 CopyResource + Map + 逐行 memcpy 全是为了填一张 QImage）
// + convert 12.4 ms（标量 BGRA→NV12，又要读 33 MB、写 12 MB）。
// 这里两条路都省掉那 33 MB 的 CPU 往返：
//   · 显卡可用：VideoProcessorBlt 直接出 NV12 纹理，只回读 12 MB（实测 10.7 ms）
//   · 显卡不可用：还是 BGRA 暂存，但**直接对着 mapped 内存转换**，不建 QImage（20.4 ms）
//
// ⚠️ 两条路的输出必须都是 BT.601 有限范围 —— 解码端就是按它反变换的。
CaptureStatus ScreenCapturer::captureNv12(QByteArray *out, int timeoutMs, QString *error)
{
    if (!out)
        return CaptureStatus::Failed;

    if (!ready_ || !duplication_) {
        setError(error, QStringLiteral("抓屏器未初始化"));
        return CaptureStatus::Failed;
    }

    ID3D11Texture2D *texture = nullptr;
    int              w       = 0;
    int              h       = 0;
    const CaptureStatus status = acquireTexture(timeoutMs, error, &texture, &w, &h);
    if (status != CaptureStatus::Ok)
        return status;

    // ---- 1) 显卡路径（自检不过 / 驱动不支持时会自己降级，本帧改走 CPU）----
    if (!nv12_)
        nv12_ = std::make_unique<Nv12Converter>();
    nv12_->bind(device_, context_);

    if (nv12_->mode() == Nv12Converter::Mode::Gpu) {
        QByteArray converted;
        QString    convertError;
        if (nv12_->convertTexture(texture, w, h, &converted, &convertError)) {
            texture->Release();
            duplication_->ReleaseFrame();
            *out = std::move(converted);
            return CaptureStatus::Ok;
        }
        // 不丢帧：这一帧照样走下面的 CPU 路径，只是慢一次。
        pathNote_ = convertError;
    } else if (pathNote_.isEmpty()) {
        pathNote_ = nv12_->statusText();
    }

    // ---- 2) CPU 直读（不建 QImage，减少一次 33 MB 拷贝）----
    if (!ensureStaging(w, h, error)) {
        texture->Release();
        duplication_->ReleaseFrame();
        return CaptureStatus::Failed;
    }

    context_->CopyResource(staging_, texture);
    texture->Release();
    duplication_->ReleaseFrame();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT                  hr = context_->Map(staging_, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        setError(error, QStringLiteral("映射暂存纹理失败"), hr);
        return CaptureStatus::Failed;
    }

    QByteArray nv12;
    const bool ok = Nv12Converter::convertCpu(static_cast<const uchar *>(mapped.pData),
                                              static_cast<int>(mapped.RowPitch), w, h, &nv12);
    context_->Unmap(staging_, 0);

    if (!ok) {
        setError(error, QStringLiteral("BGRA -> NV12 转换失败"));
        return CaptureStatus::Failed;
    }

    *out = std::move(nv12);
    return CaptureStatus::Ok;
}

void ScreenCapturer::setGpuConversionEnabled(bool on)
{
    // 提前把转换器建出来：用户可能在抓到第一帧之前就把它关掉，
    // 那时也得有个地方记住这个决定（converter 自己保存 gpuAllowed_）。
    if (!nv12_)
        nv12_ = std::make_unique<Nv12Converter>();
    nv12_->setGpuAllowed(on);
}

QString ScreenCapturer::nv12PathInfo() const
{
    if (nv12_)
        return nv12_->statusText();
    return pathNote_;
}

CursorSnapshot ScreenCapturer::cursorSnapshot() const
{
    CursorSnapshot snap;
    snap.valid    = cursorValid_;
    snap.visible  = cursorVisible_;
    snap.nx       = cursorNx_;
    snap.ny       = cursorNy_;
    snap.shapeRev = cursorShapeSet_ ? cursorShapeRev_ : 0;
    if (cursorShapeSet_)
        snap.shape = cursorShape_;
    return snap;
}

} // namespace lanrdp
