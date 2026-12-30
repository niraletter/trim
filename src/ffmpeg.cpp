#include "ffmpeg.h"

#include <algorithm>
#include <cmath>

#include <QByteArrayView>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#ifdef Q_OS_WIN
#include <dxgi.h>
#endif

namespace ffmpeg {

namespace {
// Upper bound on a probe so a hung/unresponsive file (e.g. a stalled
// network mount) can't stall the worker thread running it forever. Callers
// keep probe() off the UI thread; this bounds even that wait.
constexpr int kProbeTimeoutMs = 15000;
// Poll granularity while waiting on a thumbnail child, so cancellation is prompt.
constexpr int kThumbPollMs = 50;
// A thumbnail child that never finishes (a stalled file) must not occupy a
// thumbnail worker forever; single frames take nowhere near this long.
constexpr int kThumbTimeoutMs = 30000;

// Scan trimmed non-empty lines without per-line QByteArray allocations.
template <typename Func>
void forEachLine(QByteArrayView data, Func &&fn) {
    qsizetype pos = 0;
    while (pos < data.size()) {
        const qsizetype nl = data.indexOf('\n', pos);
        const qsizetype end = nl < 0 ? data.size() : nl;
        const QByteArrayView line = data.sliced(pos, end - pos).trimmed();
        if (!line.isEmpty())
            fn(line);
        pos = nl < 0 ? data.size() : nl + 1;
    }
}

// Streamed WebM/MKV captures (e.g. from a browser's MediaRecorder) have no
// duration in the header; scan the video stream's packet timestamps. That
// reads the whole file, so it's only the last resort: a couple of hours of
// cached video takes under a second, a slow disk up to the probe timeout.
double probePacketDuration(const QString &ffprobe, const QString &path, int streamIndex) {
    QProcess proc;
    proc.start(ffprobe, {
        "-v", "error",
        "-select_streams", QString::number(streamIndex),
        "-show_entries", "packet=pts_time,duration_time",
        "-of", "csv=p=0",
        path,
    });
    if (!proc.waitForFinished(kProbeTimeoutMs)) {
        proc.kill();
        proc.waitForFinished(-1);
        return 0.0;
    }
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0)
        return 0.0;

    // From the first timestamp, which a cut or a capture can start well past 0.
    // A single packet is a still image, not a video.
    const QByteArray out = proc.readAllStandardOutput();
    double first = 0.0, end = 0.0;
    int packets = 0;
    forEachLine(out, [&](QByteArrayView line) {
        const qsizetype comma = line.indexOf(',');
        const QByteArrayView ptsField = comma < 0 ? line : line.first(comma);
        bool ptsOk = false;
        const double pts = ptsField.toDouble(&ptsOk);
        if (!ptsOk || !std::isfinite(pts))
            return;
        double pktDur = 0.0;
        if (comma >= 0) {
            const qsizetype nextComma = line.indexOf(',', comma + 1);
            const QByteArrayView durField = nextComma < 0
                ? line.sliced(comma + 1)
                : line.sliced(comma + 1, nextComma - comma - 1);
            bool durOk = false;
            const double parsed = durField.toDouble(&durOk);
            if (durOk && std::isfinite(parsed) && parsed > 0.0)
                pktDur = parsed;
        }
        first = packets == 0 ? pts : qMin(first, pts);
        end = qMax(end, pts + pktDur);
        ++packets;
    });
    return packets > 1 ? end - first : 0.0;
}

bool parseFiniteDouble(const QJsonValue &value, double *out) {
    bool ok = false;
    const double parsed = value.toString().toDouble(&ok);
    if (!ok || !std::isfinite(parsed))
        return false;
    *out = parsed;
    return true;
}
}

QString toolPath(const QString &tool) {
    return QStandardPaths::findExecutable(tool);
}

VideoInfo probe(const QString &path) {
    VideoInfo info;
    info.path = path;

    const QString ffprobe = toolPath("ffprobe");
    if (ffprobe.isEmpty()) {
        info.error = QCoreApplication::translate("ffmpeg", "`ffprobe` was not found on your PATH. Install ffmpeg.");
        return info;
    }

    QProcess proc;
    proc.start(ffprobe, {
        "-v", "error",
        "-print_format", "json",
        "-show_format",
        "-show_streams",
        path,
    });
    if (!proc.waitForFinished(kProbeTimeoutMs)) {
        proc.kill();
        proc.waitForFinished(-1);
        info.error = QCoreApplication::translate("ffmpeg", "ffprobe timed out reading this file.");
        return info;
    }

    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
        info.error = QString::fromUtf8(proc.readAllStandardError()).trimmed();
        if (info.error.isEmpty())
            info.error = QCoreApplication::translate("ffmpeg", "ffprobe failed.");
        return info;
    }

    const QJsonDocument doc = QJsonDocument::fromJson(proc.readAllStandardOutput());
    const QJsonObject root = doc.object();
    QJsonObject stream;
    for (const QJsonValue &value : root.value("streams").toArray()) {
        const QJsonObject candidate = value.toObject();
        const QString type = candidate.value("codec_type").toString();
        // Skip embedded cover art, which ffprobe lists as a single-frame video stream.
        if (type == "video" && stream.isEmpty()
                && candidate.value("disposition").toObject().value("attached_pic").toInt() != 1)
            stream = candidate;
        else if (type == "audio")
            info.audio = true;
    }
    if (stream.isEmpty()) {
        info.error = QCoreApplication::translate("ffmpeg", "No video stream found in this file.");
        return info;
    }

    info.width = stream.value("width").toInt();
    info.height = stream.value("height").toInt();
    // Phones record sideways and say how to turn it upright, in a display
    // matrix or the older rotate tag.
    int rotation = stream.value("tags").toObject().value("rotate").toString().toInt();
    for (const QJsonValue &sideData : stream.value("side_data_list").toArray()) {
        if (sideData.toObject().contains("rotation"))
            rotation = sideData.toObject().value("rotation").toInt();
    }
    // Sized as displayed: widened for non-square pixels, like PAL's 16:15.
    const QStringList sar = stream.value("sample_aspect_ratio").toString().split(':');
    if (sar.size() == 2 && sar[0].toInt() > 0 && sar[1].toInt() > 0)
        info.width = qRound(double(info.width) * sar[0].toInt() / sar[1].toInt());
    if (qAbs(rotation) % 180 == 90)
        std::swap(info.width, info.height);

    parseFiniteDouble(root.value("format").toObject().value("start_time"), &info.start);

    // Duration can live on the stream, on the container, or (for streamed
    // WebM captures) only on the last video packet. Missing or "N/A" values
    // fall through to the next source.
    if (!parseFiniteDouble(stream.value("duration"), &info.duration)
        && !parseFiniteDouble(root.value("format").toObject().value("duration"), &info.duration)) {
        info.duration = probePacketDuration(ffprobe, path, stream.value("index").toInt());
        if (info.duration <= 0.0) {
            info.error = QCoreApplication::translate("ffmpeg", "Could not determine the video duration.");
            return info;
        }
    }

    info.ok = info.duration > 0.0;
    if (!info.ok)
        info.error = QCoreApplication::translate("ffmpeg", "Video has a zero or invalid duration.");
    return info;
}

namespace {

// The frame at `time`, or with `before`, the last frame in the `before`
// seconds up to it: decoded in order, then reversed to take the last.
QImage frameAt(const QString &path, double time, int height, double before,
               const QElapsedTimer &deadline, const std::function<bool()> &stopRequested) {
    const QString ffmpeg = toolPath("ffmpeg");
    if (ffmpeg.isEmpty())
        return {};

    QStringList args = {"-loglevel", "error", "-ss", QString::number(qMax(time - before, 0.0), 'f', 3)};
    if (before > 0.0)
        args << "-t" << QString::number(qMin(before, time), 'f', 3);
    args << "-i" << path << "-frames:v" << "1"
         << "-vf" << QString("scale=-1:%1%2").arg(height).arg(before > 0.0 ? ",reverse" : "")
         << "-f" << "image2pipe" << "-vcodec" << "mjpeg" << "pipe:1";
    QProcess proc;
    proc.start(ffmpeg, args);

    // Poll instead of waitForFinished(-1) so a stop request can kill the child
    // promptly — otherwise a worker thread would block until ffmpeg finishes
    // on its own. The deadline bounds the wait even if nobody asks to stop.
    while (!proc.waitForFinished(kThumbPollMs)) {
        if (proc.state() == QProcess::NotRunning)
            break;  // failed to start, or exited between polls
        if ((stopRequested && stopRequested())
            || deadline.elapsed() > kThumbTimeoutMs) {
            proc.kill();
            proc.waitForFinished(-1);
            return {};
        }
    }

    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0)
        return {};

    const QByteArray data = proc.readAllStandardOutput();
    QImage img;
    img.loadFromData(data, "JPEG");
    return img;
}

}  // namespace

QImage thumbnail(const QString &path, double time, int height,
                 const std::function<bool()> &stopRequested) {
    QElapsedTimer deadline;  // one for every attempt, so a stalled file costs one timeout
    deadline.start();
    QImage image = frameAt(path, time, height, 0.0, deadline, stopRequested);
    // Past the last frame, which a video stream can end before the file does
    // (or a slow frame rate leaves a while before the end), ffmpeg gives
    // nothing: show the last frame before then rather than a blank. A second
    // back covers any ordinary frame rate; 30 s, a recording's still last
    // frame, held long past its start.
    for (double before : {1.0, 30.0}) {
        if (!image.isNull() || time <= 0.0 || deadline.elapsed() > kThumbTimeoutMs
            || (stopRequested && stopRequested()))
            break;
        image = frameAt(path, time, height, before, deadline, stopRequested);
    }
    return image;
}

QList<double> frameTimes(const QString &path, double start) {
    const QString ffprobe = toolPath("ffprobe");
    if (ffprobe.isEmpty())
        return {};
    QProcess proc;
    proc.start(ffprobe, {"-v", "error", "-select_streams", "V:0",
               "-show_entries", "packet=pts_time", "-of", "csv=p=0", path});
    if (!proc.waitForFinished(kProbeTimeoutMs)) {
        proc.kill();
        proc.waitForFinished(1000);
        return {};
    }
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0)
        return {};
    const QByteArray out = proc.readAllStandardOutput();
    QList<double> times;
    times.reserve(out.count('\n'));
    forEachLine(out, [&](QByteArrayView line) {
        const qsizetype comma = line.indexOf(',');
        const QByteArrayView field = comma < 0 ? line : line.first(comma);
        bool ok = false;
        const double time = field.toDouble(&ok);
        if (ok && std::isfinite(time))
            times.append(time - start);
    });
    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());
    return times;
}

QStringList shownFrameArgs(const QString &path, double pts) {
    // Packets only, nothing decoded, so reaching back 30s is cheap. That
    // covers a recording's still last frame, held long past its start. The
    // 10s past it covers B-frames, whose packets come after later frames',
    // by a few frames: seconds, at a frame a second. Leaving the start empty
    // near zero keeps negative-PTS packets at the beginning of the stream.
    const double from = pts - 30.0;
    const QString interval = from > 0.0
        ? QString("%1%%2").arg(from, 0, 'f', 3).arg(pts + 10.0, 0, 'f', 3)
        : QString("%%1").arg(pts + 10.0, 0, 'f', 3);
    return {
        "-v", "error",
        "-select_streams", "V:0",
        "-read_intervals", interval,
        "-show_entries", "packet=pts_time,flags",
        "-of", "csv=p=0",
        path,
    };
}

ShownFrame shownFrame(const QByteArray &packets, double pts) {
    QList<std::pair<double, bool>> listed;  // time, keyframe
    bool hasShown = false;
    double shown = 0.0;
    for (const QByteArray &line : packets.split('\n')) {
        // "time,flags", with empty fields after it in some containers.
        const QList<QByteArray> fields = line.trimmed().split(',');
        bool ok = false;
        const double time = fields.value(0).toDouble(&ok);
        if (!ok || !std::isfinite(time))
            continue;
        listed.append({time, fields.value(1).startsWith('K')});
        if (time <= pts + 0.0005) {
            shown = hasShown ? qMax(shown, time) : time;
            hasShown = true;
        }
    }
    ShownFrame frame;
    frame.time = hasShown ? shown : pts;
    for (const auto &[time, key] : listed) {
        if (key && time <= frame.time) {
            frame.keyframe = frame.hasKeyframe ? qMax(frame.keyframe, time) : time;
            frame.hasKeyframe = true;
        }
    }
    return frame;
}

QStringList frameArgs(const QString &path, double frameTime, double keyframeTime,
                      const QString &pngPath) {
    // Jump to the keyframe, then decode up to a hair before the frame's start
    // (which ffprobe printed rounded). Jumping anywhere else can come up
    // empty: MPEG-TS has no index, so it lands mid-stream with nothing to
    // decode from.
    const double target = qMax(frameTime - 0.0005, 0.0);
    const double jump = qBound(0.0, keyframeTime, target);
    return {
        "-loglevel", "error",
        "-y",
        "-ss", QString::number(jump, 'f', 6),
        "-i", path,
        "-ss", QString::number(target - jump, 'f', 6),
        "-frames:v", "1",
        "-vf", "scale=round(iw*sar):ih,setsar=1",
        pngPath,
    };
}

namespace {
QString cleanGpuName(QString name) {
    name.remove(QStringLiteral("(R)"));
    name.remove(QStringLiteral("(TM)"));
    name.remove(QStringLiteral("(C)"));
    name.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
    return name.trimmed();
}

QString shortGpuName(const QString &name) {
    QString s = name;
    s.remove(QStringLiteral("NVIDIA GeForce "));
    s.remove(QStringLiteral("NVIDIA "));
    s.remove(QStringLiteral("Intel Corporation "));
    s.remove(QStringLiteral("Intel "));
    s.remove(QStringLiteral("AMD Radeon "));
    s.remove(QStringLiteral("AMD "));
    s.remove(QStringLiteral(" Laptop GPU"));
    s.remove(QStringLiteral(" Graphics"));
    s = s.trimmed();
    if (s.size() > 22)
        s = s.left(22).trimmed();
    return s.isEmpty() ? name : s;
}

struct GpuCandidate {
    QString id;        // e.g. "nvenc:0", "vaapi:/dev/dri/renderD128", "qsv:0", "amf:0", "mf"
    QString codec;     // e.g. "h264_nvenc"
    QString name;      // e.g. "NVIDIA GeForce RTX 4060"
    QString tag;       // e.g. "NVENC", "VA-API", "QSV", "AMF", "MF"
    bool discrete = false;
    quint64 vramBytes = 0;
};

QString encoderKind(const QString &id) {
    const int colon = id.indexOf(QLatin1Char(':'));
    return colon >= 0 ? id.left(colon) : id;
}

QString encoderDevice(const QString &id) {
    const int colon = id.indexOf(QLatin1Char(':'));
    return colon >= 0 ? id.mid(colon + 1) : QString();
}

bool testHardwareEncoder(const QString &ffmpegBin, const QString &id) {
    const QString kind = encoderKind(id);
    const QString dev = encoderDevice(id);

    QStringList args = {"-hide_banner", "-loglevel", "error"};
    if (kind == QLatin1String("vaapi")) {
        const QString node = dev.isEmpty() ? QStringLiteral("/dev/dri/renderD128") : dev;
        if (!QFileInfo::exists(node))
            return false;
        args << "-vaapi_device" << node;
    } else if (kind == QLatin1String("qsv") && !dev.isEmpty()) {
#ifdef Q_OS_WIN
        args << "-init_hw_device" << QStringLiteral("d3d11va=d3d:%1").arg(dev)
             << "-init_hw_device" << "qsv=qs@d3d"
             << "-filter_hw_device" << "qs";
#endif
    }

    args << "-f" << "lavfi" << "-i" << "color=c=black:s=256x256:d=0.04";

    if (kind == QLatin1String("vaapi")) {
        args << "-vf" << "format=nv12,hwupload" << "-c:v" << "h264_vaapi";
    } else if (kind == QLatin1String("nvenc")) {
        args << "-pix_fmt" << "yuv420p" << "-c:v" << "h264_nvenc";
        if (!dev.isEmpty())
            args << "-gpu" << dev;
    } else if (kind == QLatin1String("qsv")) {
        args << "-pix_fmt" << "nv12" << "-c:v" << "h264_qsv";
    } else if (kind == QLatin1String("amf")) {
        args << "-pix_fmt" << "yuv420p" << "-c:v" << "h264_amf";
    } else if (kind == QLatin1String("mf")) {
        args << "-pix_fmt" << "nv12" << "-c:v" << "h264_mf";
    } else {
        return false;
    }
    args << "-f" << "null" << "-";

    QProcess proc;
    proc.start(ffmpegBin, args);
    if (!proc.waitForFinished(3500)) {
        proc.kill();
        proc.waitForFinished(500);
        return false;
    }
    return proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
}

#ifdef Q_OS_WIN
QList<GpuCandidate> enumeratePlatformGpus() {
    QList<GpuCandidate> candidates;
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) || !factory)
        return candidates;

    struct RawAdapter {
        UINT dxgiIndex = 0;
        UINT vendorId = 0;
        QString name;
        quint64 vram = 0;
    };
    QList<RawAdapter> adapters;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1 *adapter = nullptr;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
            break;
        if (!adapter)
            continue;
        DXGI_ADAPTER_DESC1 desc {};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            adapters.append({
                i,
                desc.VendorId,
                cleanGpuName(QString::fromWCharArray(desc.Description)),
                static_cast<quint64>(desc.DedicatedVideoMemory),
            });
        }
        adapter->Release();
    }
    factory->Release();

    // Assign per-vendor GPU indices before sorting by VRAM so -gpu N matches CUDA/NVENC order.
    int nvIndex = 0;
    for (const RawAdapter &a : adapters) {
        const bool discrete = a.vram >= (1024ULL * 1024ULL * 1024ULL);  // >= 1 GiB dedicated VRAM
        if (a.vendorId == 0x10DE) {
            candidates.append({QStringLiteral("nvenc:%1").arg(nvIndex++), QStringLiteral("h264_nvenc"),
                               a.name, QStringLiteral("NVENC"), true, a.vram});
        } else if (a.vendorId == 0x8086) {
            candidates.append({QStringLiteral("qsv:%1").arg(a.dxgiIndex), QStringLiteral("h264_qsv"),
                               a.name, QStringLiteral("QSV"), discrete, a.vram});
        } else if (a.vendorId == 0x1002) {
            candidates.append({QStringLiteral("amf:%1").arg(a.dxgiIndex), QStringLiteral("h264_amf"),
                               a.name, QStringLiteral("AMF"), discrete, a.vram});
        }
    }

    // Prefer discrete GPUs (highest VRAM first) over integrated GPUs.
    std::stable_sort(candidates.begin(), candidates.end(), [](const GpuCandidate &a, const GpuCandidate &b) {
        if (a.discrete != b.discrete)
            return a.discrete > b.discrete;
        return a.vramBytes > b.vramBytes;
    });
    return candidates;
}
#else
QString readTrimmedFile(const QString &path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
}

QString pciDeviceName(const QString &pciSlot) {
    const QString lspci = toolPath(QStringLiteral("lspci"));
    if (lspci.isEmpty() || pciSlot.isEmpty())
        return {};
    QProcess proc;
    proc.start(lspci, {"-s", pciSlot});
    if (!proc.waitForFinished(1500) || proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0)
        return {};
    const QString line = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
    // Format: "00:02.0 VGA compatible controller: Intel Corporation Raptor Lake-P [Iris Xe Graphics] (rev 04)"
    const int colon = line.indexOf(QStringLiteral(": "));
    if (colon < 0)
        return {};
    QString desc = line.mid(colon + 2).trimmed();
    const int rev = desc.lastIndexOf(QStringLiteral(" (rev "));
    if (rev > 0)
        desc = desc.left(rev).trimmed();
    // If bracketed marketing name exists (e.g. "[Iris Xe Graphics]"), make it readable.
    const int lb = desc.indexOf(QLatin1Char('['));
    const int rb = desc.indexOf(QLatin1Char(']'), lb + 1);
    if (lb > 0 && rb > lb) {
        const QString vendor = desc.startsWith(QStringLiteral("Intel")) ? QStringLiteral("Intel ")
                             : desc.startsWith(QStringLiteral("AMD")) || desc.startsWith(QStringLiteral("Advanced Micro")) ? QStringLiteral("AMD ")
                             : desc.startsWith(QStringLiteral("NVIDIA")) ? QStringLiteral("NVIDIA ")
                             : QString();
        return cleanGpuName(vendor + desc.mid(lb + 1, rb - lb - 1));
    }
    return cleanGpuName(desc);
}

QList<GpuCandidate> enumeratePlatformGpus() {
    QList<GpuCandidate> candidates;

    // 1. NVIDIA GPUs via nvidia-smi (supports multi-GPU: 0, 1, 2, ...).
    const QString nvidiaSmi = toolPath(QStringLiteral("nvidia-smi"));
    if (!nvidiaSmi.isEmpty()) {
        QProcess smi;
        smi.start(nvidiaSmi, {"--query-gpu=index,name,memory.total", "--format=csv,noheader,nounits"});
        if (smi.waitForFinished(2000) && smi.exitStatus() == QProcess::NormalExit && smi.exitCode() == 0) {
            const QList<QByteArray> lines = smi.readAllStandardOutput().split('\n');
            for (const QByteArray &raw : lines) {
                const QString line = QString::fromUtf8(raw).trimmed();
                if (line.isEmpty())
                    continue;
                const QStringList parts = line.split(QLatin1Char(','));
                if (parts.size() < 2)
                    continue;
                const QString idx = parts[0].trimmed();
                const QString name = cleanGpuName(parts[1].trimmed());
                const quint64 vramMb = parts.size() >= 3 ? parts[2].trimmed().toULongLong() : 4096ULL;
                candidates.append({QStringLiteral("nvenc:%1").arg(idx), QStringLiteral("h264_nvenc"),
                                   name, QStringLiteral("NVENC"), true, vramMb * 1024ULL * 1024ULL});
            }
        }
    }

    // 2. All DRM render nodes (/dev/dri/renderD128, renderD129, ...).
    const QDir driDir(QStringLiteral("/dev/dri"));
    const QStringList nodes = driDir.entryList({QStringLiteral("renderD*")}, QDir::System, QDir::Name);
    for (const QString &node : nodes) {
        const QString devPath = driDir.filePath(node);
        const QString sysDev = QStringLiteral("/sys/class/drm/%1/device").arg(node);
        const QString vendor = readTrimmedFile(sysDev + QStringLiteral("/vendor")).toLower();
        if (vendor == QLatin1String("0x10de"))
            continue;  // Handled via NVENC above.

        const QString pciSlot = QFileInfo(sysDev).symLinkTarget().section(QLatin1Char('/'), -1);
        QString name = pciDeviceName(pciSlot);
        if (name.isEmpty()) {
            name = vendor == QLatin1String("0x8086") ? QStringLiteral("Intel GPU (%1)").arg(node)
                 : vendor == QLatin1String("0x1002") ? QStringLiteral("AMD GPU (%1)").arg(node)
                                                     : QStringLiteral("GPU (%1)").arg(node);
        }
        const quint64 vram = readTrimmedFile(sysDev + QStringLiteral("/mem_info_vram_total")).toULongLong();
        const bool discrete = vram >= (1024ULL * 1024ULL * 1024ULL);
        candidates.append({QStringLiteral("vaapi:%1").arg(devPath), QStringLiteral("h264_vaapi"),
                           name, QStringLiteral("VA-API"), discrete, vram});
    }

    std::stable_sort(candidates.begin(), candidates.end(), [](const GpuCandidate &a, const GpuCandidate &b) {
        if (a.discrete != b.discrete)
            return a.discrete > b.discrete;
        return a.vramBytes > b.vramBytes;
    });
    return candidates;
}
#endif
}  // namespace

QList<EncoderOption> detectEncoders() {
    QList<EncoderOption> result;
    const QString ffmpegBin = toolPath(QStringLiteral("ffmpeg"));
    if (ffmpegBin.isEmpty()) {
        result.append({QStringLiteral("auto"), QStringLiteral("Auto (CPU)")});
        result.append({QStringLiteral("cpu"), QStringLiteral("CPU (x264)")});
        return result;
    }

    QProcess listProc;
    listProc.start(ffmpegBin, {"-hide_banner", "-encoders"});
    QByteArray available;
    if (listProc.waitForFinished(3000) && listProc.exitStatus() == QProcess::NormalExit
        && listProc.exitCode() == 0) {
        available = listProc.readAllStandardOutput();
    }

    const QList<GpuCandidate> candidates = enumeratePlatformGpus();
    QList<EncoderOption> detected;
    QString bestShort;

    for (const GpuCandidate &c : candidates) {
        if (!available.isEmpty() && !available.contains(c.codec.toUtf8()))
            continue;
        if (testHardwareEncoder(ffmpegBin, c.id)) {
            if (bestShort.isEmpty())
                bestShort = shortGpuName(c.name);
            detected.append({c.id, QStringLiteral("%1 (%2)").arg(c.name, c.tag)});
        }
    }

#ifdef Q_OS_WIN
    // Fallback to Windows Media Foundation if no vendor GPU encoder passed.
    if (detected.isEmpty() && (available.isEmpty() || available.contains("h264_mf"))) {
        if (testHardwareEncoder(ffmpegBin, QStringLiteral("mf"))) {
            bestShort = QStringLiteral("GPU");
            detected.append({QStringLiteral("mf"), QStringLiteral("Media Foundation (GPU)")});
        }
    }
#endif

    result.append({QStringLiteral("auto"),
                   bestShort.isEmpty() ? QStringLiteral("Auto (CPU)")
                                       : QStringLiteral("Auto (%1)").arg(bestShort)});
    if (detected.size() >= 2) {
        result.append({QStringLiteral("all_gpus"),
                       QStringLiteral("All GPUs (%1x Parallel)").arg(detected.size())});
    }
    result.append(detected);
    result.append({QStringLiteral("cpu"), QStringLiteral("CPU (x264)")});
    return result;
}

QStringList concatCopyArgs(const QString &concatListPath, const QString &dst) {
    return {
        "-y", "-loglevel", "error",
        "-f", "concat", "-safe", "0",
        "-i", concatListPath,
        "-c", "copy",
        "-movflags", "+faststart",
        dst,
    };
}

QStringList trimArgs(const QList<Segment> &segments, const QString &dst,
                     int width, int height, int scaleHeight, const QString &encoder) {
    const QString kind = encoderKind(encoder);
    const QString dev = encoderDevice(encoder);

    bool audio = false;
    bool mixed = false;
    for (const Segment &segment : segments) {
        audio = audio || segment.audio;
        mixed = mixed || segment.path != segments.first().path;
    }

    // Machine-readable progress on stdout (errors stay on stderr), so the UI
    // can show how far along the encode is.
    QStringList args = {"-y", "-loglevel", "error", "-progress", "pipe:1"};
    if (kind == QLatin1String("vaapi")) {
        args << "-vaapi_device" << (dev.isEmpty() ? QStringLiteral("/dev/dri/renderD128") : dev);
    } else if (kind == QLatin1String("qsv") && !dev.isEmpty()) {
#ifdef Q_OS_WIN
        args << "-init_hw_device" << QStringLiteral("d3d11va=d3d:%1").arg(dev)
             << "-init_hw_device" << "qsv=qs@d3d"
             << "-filter_hw_device" << "qs";
#endif
    }
    // One input per segment: -ss before -i seeks fast and -t bounds it, so
    // only what survives the cut is decoded. The concat filter joins them.
    // V:0 is the first video stream that isn't cover art, as probe picks.
    QString graph;
    QString inputs;
    for (int i = 0; i < segments.size(); ++i) {
        const Segment &segment = segments[i];
        const QString length = QString::number(qMax(segment.end - segment.start, 0.0), 'f', 3);
        args << "-ss" << QString::number(segment.start, 'f', 3) << "-t" << length
             << "-i" << segment.path;
        if (!mixed) {
            inputs += QString("[%1:V:0]").arg(i) + (audio ? QString("[%1:a:0]").arg(i) : QString());
            continue;
        }
        // Concat needs one frame size and one audio format throughout. Pixels
        // are squared first, so non-square video keeps its shape; -1 centres
        // the padding; H.264 encoders need even sides.
        graph += QString("[%1:V:0]scale='trunc(iw*sar/2)*2':ih,setsar=1,"
                         "scale=%2:%3:force_original_aspect_ratio=decrease,"
                         "pad=%2:%3:-1:-1,setsar=1,format=yuv420p[v%1];")
                     .arg(i).arg(width / 2 * 2).arg(height / 2 * 2);
        if (segment.audio)
            graph += QString("[%1:a:0]aresample=48000,aformat=sample_fmts=fltp:channel_layouts=stereo[a%1];").arg(i);
        else if (audio)
            graph += QString("anullsrc=r=48000:cl=stereo,atrim=duration=%2,aformat=sample_fmts=fltp[a%1];")
                         .arg(i).arg(length);
        inputs += QString("[v%1]").arg(i) + (audio ? QString("[a%1]").arg(i) : QString());
    }
    graph += inputs + QString("concat=n=%1:v=1:a=%2").arg(segments.size()).arg(audio ? 1 : 0);
    const QString vOut = kind == QLatin1String("vaapi") ? QStringLiteral("[v_sw]") : QStringLiteral("[v]");
    // Cap the shorter side, judged on the decoded (rotation-applied) frame, so
    // portrait and landscape both keep their aspect ratio. -2 keeps the other
    // side divisible by two, which H.264 requires.
    if (scaleHeight > 0)
        graph += QString("[joined]%1;[joined]scale='if(gt(iw,ih),-2,%2)':'if(gt(iw,ih),%2,-2)'%3")
                     .arg(audio ? "[a]" : "").arg(scaleHeight).arg(vOut);
    // H.264 needs even sides. Judged on the decoded frame, since the probed
    // size is the displayed one; cropping the odd pixel keeps pixels square.
    else if (!mixed)
        graph += QString("[joined]%1;[joined]crop=trunc(iw/2)*2:trunc(ih/2)*2:0:0%2")
                     .arg(audio ? "[a]" : "").arg(vOut);
    else
        graph += vOut + (audio ? QStringLiteral("[a]") : QString());

    if (kind == QLatin1String("vaapi"))
        graph += QStringLiteral(";[v_sw]format=nv12,hwupload[v]");

    args << "-filter_complex" << graph << "-map" << "[v]";
    if (audio)
        args << "-map" << "[a]" << "-c:a" << "aac";

    // +faststart puts the moov atom up front so shared clips start playing
    // before they finish downloading.
    if (kind == QLatin1String("vaapi")) {
        args << "-c:v" << "h264_vaapi" << "-qp" << "20";
    } else if (kind == QLatin1String("nvenc")) {
        args << "-c:v" << "h264_nvenc" << "-pix_fmt" << "yuv420p"
             << "-preset" << "p4" << "-cq" << "20";
        if (!dev.isEmpty())
            args << "-gpu" << dev;
    } else if (kind == QLatin1String("qsv")) {
        args << "-c:v" << "h264_qsv" << "-pix_fmt" << "nv12"
             << "-preset" << "veryfast" << "-global_quality" << "20";
    } else if (kind == QLatin1String("amf")) {
        args << "-c:v" << "h264_amf" << "-pix_fmt" << "yuv420p"
             << "-quality" << "balanced" << "-rc" << "cqp"
             << "-qp_i" << "20" << "-qp_p" << "20";
    } else if (kind == QLatin1String("mf")) {
        args << "-c:v" << "h264_mf" << "-pix_fmt" << "nv12"
             << "-rate_control" << "quality" << "-quality" << "80";
    } else {
        args << "-c:v" << "libx264" << "-pix_fmt" << "yuv420p"
             << "-preset" << "veryfast" << "-crf" << "18";
    }
    args << "-movflags" << "+faststart" << dst;
    return args;
}

}  // namespace ffmpeg
