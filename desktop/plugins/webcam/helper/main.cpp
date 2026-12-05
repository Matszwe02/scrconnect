/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

// kdeconnect-webcam: a virtual camera (v4l2loopback and/or PipeWire) per phone camera; the phone streams only while used

#include <QCommandLineParser>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QPainter>
#include <QProcess>
#include <QTextStream>
#include <QTimer>

#include <cstring>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <vector>

#ifdef HAVE_PIPEWIRE
#include <atomic>
#include <mutex>
#include <pipewire/pipewire.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#endif

#include "../../screenmirror/scrcpyprotocol.h"
#include "../../screenmirror/videodecoder.h"

using namespace Qt::StringLiterals;

namespace
{
class Sink
{
public:
    virtual ~Sink() = default;
    virtual void write(const QByteArray &frame) = 0;
    virtual bool inUse() = 0;
};

// v4l2loopback 0.13+: event with the number of apps streaming from the device
constexpr quint32 kClientUsageEvent = V4L2_EVENT_PRIVATE_START + 0x08E00000 + 1;

// v4l2loopback < 0.13 only registers a writer on STREAMON; without it the device gets stuck after close
void claimWriter(int fd)
{
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    ioctl(fd, VIDIOC_STREAMON, &type);
}

// The module checks S_FMT against the capabilities it reported last
bool setFormat(int fd, v4l2_format &format)
{
    v4l2_capability capability{};
    ioctl(fd, VIDIOC_QUERYCAP, &capability);
    return ioctl(fd, VIDIOC_S_FMT, &format) == 0;
}

// Frees a device left stuck by an earlier writer
bool unstick(const QByteArray &path)
{
    const int fd = ::open(path.constData(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    v4l2_capability capability{};
    const bool stuck = ioctl(fd, VIDIOC_QUERYCAP, &capability) == 0 && (capability.capabilities & V4L2_CAP_DEVICE_CAPS)
        && !(capability.device_caps & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_OUTPUT));
    if (stuck) {
        claimWriter(fd);
    }
    ::close(fd);
    return stuck;
}

class V4l2Sink : public Sink
{
public:
    explicit V4l2Sink(int fd)
        : m_fd(fd)
    {
        v4l2_event_subscription subscription{};
        subscription.type = kClientUsageEvent;
        subscription.flags = V4L2_EVENT_SUB_FL_SEND_INITIAL;
        m_usageEvents = ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &subscription) == 0;
        if (!m_usageEvents) {
            v4l2_priority priority = V4L2_PRIORITY_BACKGROUND;
            ioctl(fd, VIDIOC_S_PRIORITY, &priority);
        }
    }
    ~V4l2Sink() override
    {
        ::close(m_fd);
    }

    static std::unique_ptr<Sink> open(const QString &label, int width, int height, bool *exists, bool quiet)
    {
        *exists = false;
        const QDir sys(u"/sys/class/video4linux"_s);
        for (const QString &entry : sys.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            QFile name(sys.filePath(entry + u"/name"_s));
            if (!name.open(QIODevice::ReadOnly) || QString::fromUtf8(name.readAll()).trimmed() != label) {
                continue;
            }
            *exists = true;
            const QString path = u"/dev/"_s + entry;
            const QByteArray file = QFile::encodeName(path);
            const int fd = ::open(file.constData(), O_WRONLY | O_CLOEXEC);
            v4l2_format format{};
            format.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
            format.fmt.pix.width = width;
            format.fmt.pix.height = height;
            format.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
            format.fmt.pix.field = V4L2_FIELD_NONE;
            format.fmt.pix.bytesperline = width * 2;
            format.fmt.pix.sizeimage = width * height * 2;
            format.fmt.pix.colorspace = V4L2_COLORSPACE_SMPTE170M;
            const v4l2_format wanted = format;
            bool set = fd >= 0 && setFormat(fd, format);
            int error = errno;
            if (!set && fd >= 0 && error == EINVAL && unstick(file)) {
                format = wanted;
                set = setFormat(fd, format);
                error = errno;
            }
            if (set && int(format.fmt.pix.width) == width && int(format.fmt.pix.height) == height && format.fmt.pix.pixelformat == V4L2_PIX_FMT_YUYV) {
                claimWriter(fd); // before the constructor lowers the priority: the module would refuse it then
                return std::make_unique<V4l2Sink>(fd);
            }
            if (!quiet) {
                const QString reason = set ? u"it keeps %1x%2 from an earlier use"_s.arg(format.fmt.pix.width).arg(format.fmt.pix.height)
                                           : QString::fromLocal8Bit(strerror(error));
                qWarning().noquote() << "Cannot use" << path << "-" << reason << "- trying again while another program has it open";
            }
            if (fd >= 0) {
                ::close(fd);
            }
        }
        return nullptr;
    }

    void write(const QByteArray &frame) override
    {
        [[maybe_unused]] const auto written = ::write(m_fd, frame.constData(), frame.size());
    }

    bool inUse() override
    {
        if (m_usageEvents) {
            pollfd pending{m_fd, POLLPRI, 0};
            while (::poll(&pending, 1, 0) > 0 && (pending.revents & POLLPRI)) {
                v4l2_event event{};
                if (ioctl(m_fd, VIDIOC_DQEVENT, &event) != 0) {
                    break;
                }
                if (event.type == kClientUsageEvent) {
                    std::memcpy(&m_streamingApps, event.u.data, sizeof(m_streamingApps));
                }
            }
            return m_streamingApps > 0;
        }
        // Older modules: someone else has it open when the highest priority is above the helper's (background) one
        v4l2_priority highest = V4L2_PRIORITY_UNSET;
        return ioctl(m_fd, VIDIOC_G_PRIORITY, &highest) == 0 && highest > V4L2_PRIORITY_BACKGROUND;
    }

private:
    int m_fd;
    bool m_usageEvents = false;
    quint32 m_streamingApps = 0;
};

#ifdef HAVE_PIPEWIRE
class PipeWire : public Sink
{
public:
    ~PipeWire() override
    {
        if (!m_loop) {
            return;
        }
        pw_thread_loop_stop(m_loop);
        if (m_stream) {
            pw_stream_destroy(m_stream);
        }
        pw_thread_loop_destroy(m_loop);
    }

    bool init(const QString &name, const QString &description, QSize size)
    {
        pw_init(nullptr, nullptr);
        m_size = size;
        m_loop = pw_thread_loop_new("kdeconnect-webcam", nullptr);
        if (!m_loop) {
            return false;
        }
        m_events.version = PW_VERSION_STREAM_EVENTS;
        m_events.state_changed = [](void *self, pw_stream_state, pw_stream_state state, const char *) {
            static_cast<PipeWire *>(self)->m_streaming = state == PW_STREAM_STATE_STREAMING;
        };
        m_events.process = [](void *self) {
            static_cast<PipeWire *>(self)->process();
        };
        pw_properties *properties = pw_properties_new(PW_KEY_MEDIA_CLASS, "Video/Source", PW_KEY_MEDIA_ROLE, "Camera", PW_KEY_MEDIA_TYPE, "Video",
                                                      PW_KEY_NODE_NAME, name.toUtf8().constData(), PW_KEY_NODE_DESCRIPTION, description.toUtf8().constData(),
                                                      nullptr);
        const int stride = size.width() * 2;
        uint8_t buffer[1024];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        spa_video_info_raw raw{};
        raw.format = SPA_VIDEO_FORMAT_YUY2;
        raw.size = SPA_RECTANGLE(uint32_t(size.width()), uint32_t(size.height()));
        raw.framerate = SPA_FRACTION(30, 1);
        const spa_pod *params[] = {
            spa_format_video_raw_build(&builder, SPA_PARAM_EnumFormat, &raw),
            static_cast<const spa_pod *>(spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                                                                    SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(6, 2, 16),
                                                                    SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
                                                                    SPA_PARAM_BUFFERS_size, SPA_POD_Int(stride * size.height()),
                                                                    SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride),
                                                                    SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd)))),
        };
        pw_thread_loop_lock(m_loop);
        m_stream = pw_stream_new_simple(pw_thread_loop_get_loop(m_loop), "kdeconnect-webcam", properties, &m_events, this);
        const bool connected = m_stream
            && pw_stream_connect(m_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, pw_stream_flags(PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS), params, 2) >= 0;
        pw_thread_loop_unlock(m_loop);
        return connected && pw_thread_loop_start(m_loop) == 0;
    }

    void write(const QByteArray &frame) override
    {
        std::lock_guard lock(m_mutex);
        m_frame = frame;
    }

    bool inUse() override
    {
        return m_streaming;
    }

private:
    void process()
    {
        pw_buffer *buffer = pw_stream_dequeue_buffer(m_stream);
        if (!buffer) {
            return;
        }
        spa_data &data = buffer->buffer->datas[0];
        const uint32_t size = uint32_t(m_size.width() * m_size.height() * 2);
        if (data.data && data.maxsize >= size) {
            std::lock_guard lock(m_mutex);
            if (m_frame.size() == qsizetype(size)) {
                std::memcpy(data.data, m_frame.constData(), size);
            }
            data.chunk->offset = 0;
            data.chunk->size = size;
            data.chunk->stride = m_size.width() * 2;
        }
        pw_stream_queue_buffer(m_stream, buffer);
    }

    QSize m_size;
    pw_thread_loop *m_loop = nullptr;
    pw_stream *m_stream = nullptr;
    pw_stream_events m_events{};
    std::mutex m_mutex;
    QByteArray m_frame;
    std::atomic<bool> m_streaming = false;
};
#endif

// 0xffRRGGBB pixels to packed YUYV, BT.601 limited range
QByteArray toYuyv(const QImage &image)
{
    QByteArray out(image.width() * image.height() * 2, Qt::Uninitialized);
    auto *o = reinterpret_cast<uchar *>(out.data());
    for (int y = 0; y < image.height(); ++y) {
        const auto *row = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = 0; x + 1 < image.width(); x += 2, o += 4) {
            const QRgb a = row[x];
            const QRgb b = row[x + 1];
            const int r = (qRed(a) + qRed(b)) / 2, g = (qGreen(a) + qGreen(b)) / 2, bl = (qBlue(a) + qBlue(b)) / 2;
            o[0] = uchar(((66 * qRed(a) + 129 * qGreen(a) + 25 * qBlue(a) + 128) >> 8) + 16);
            o[1] = uchar(qBound(0, ((-38 * r - 74 * g + 112 * bl + 128) >> 8) + 128, 255));
            o[2] = uchar(((66 * qRed(b) + 129 * qGreen(b) + 25 * qBlue(b) + 128) >> 8) + 16);
            o[3] = uchar(qBound(0, ((112 * r - 94 * g - 18 * bl + 128) >> 8) + 128, 255));
        }
    }
    return out;
}

class Camera : public QObject
{
    Q_OBJECT
public:
    Camera(const QString &deviceId, const QJsonObject &spec, std::vector<std::unique_ptr<Sink>> sinks, QSize frameSize, QObject *parent)
        : QObject(parent)
        , m_plugin(u"org.kde.kdeconnect"_s, u"/modules/kdeconnect/devices/%1/webcam"_s.arg(deviceId), u"org.kde.kdeconnect.device.webcam"_s)
        , m_spec(spec)
        , m_sinks(std::move(sinks))
        , m_frameSize(frameSize)
    {
        QDBusConnection::sessionBus().connect(m_plugin.service(), m_plugin.path(), m_plugin.interface(), u"statusChanged"_s, this, SLOT(onStatus(QString, QString, QString)));
        connect(&m_socket, &QLocalSocket::readyRead, this, &Camera::readVideo);
        connect(&m_socket, &QLocalSocket::disconnected, this, [this] {
            m_streamId.clear();
        });
        // Black until the video comes, or apps may give up
        auto *placeholder = new QTimer(this);
        connect(placeholder, &QTimer::timeout, this, [this, black = QByteArray("\x10\x80", 2).repeated(qsizetype(frameSize.width()) * frameSize.height())] {
            if (!m_lastFrame.isValid() || m_lastFrame.elapsed() > 700) {
                write(black);
            }
        });
        placeholder->start(200);
        auto *pollTimer = new QTimer(this);
        connect(pollTimer, &QTimer::timeout, this, &Camera::poll);
        pollTimer->start(1000);
    }

private Q_SLOTS:
    void onStatus(const QString &streamId, const QString &state, const QString &)
    {
        if (streamId != m_streamId) {
            return;
        }
        m_streamId.clear();
        m_socket.abort();
        if (state != "stopped"_L1 && state != "busy"_L1) {
            m_failure.start();
        }
    }

private:
    void write(const QByteArray &frame)
    {
        for (const auto &sink : m_sinks) {
            sink->write(frame);
        }
    }

    // Starts the stream when an app opens the camera twice in a row, stops it when unused
    void poll()
    {
        bool inUse = false;
        for (const auto &sink : m_sinks) {
            inUse |= sink->inUse(); // every sink must be asked
        }
        if (inUse) {
            m_lastUse.start();
        }
        if (m_streamId.isEmpty() && inUse && m_wasInUse && !(m_failure.isValid() && m_failure.elapsed() < 15000)) {
            const QDBusReply<QString> id = m_plugin.call(u"startStream"_s,
                                                         m_spec.value("id"_L1).toString(),
                                                         m_spec.value("width"_L1).toInt(),
                                                         m_spec.value("height"_L1).toInt(),
                                                         VideoDecoder::preferredCodec());
            if (id.isValid() && !id.value().isEmpty()) {
                m_streamId = id.value();
                m_parser = Scrcpy::VideoParser();
                m_decoder.close();
                m_socket.connectToServer(u"kdeconnect-webcam-"_s + m_streamId);
            }
        } else if (!m_streamId.isEmpty() && m_lastUse.elapsed() > 5000) {
            m_plugin.call(QDBus::NoBlock, u"stopStream"_s, std::exchange(m_streamId, {}));
            m_socket.abort();
        }
        m_wasInUse = inUse;
    }

    void readVideo()
    {
        bool decoded = false;
        for (const Scrcpy::VideoEvent &event : m_parser.push(m_socket.readAll())) {
            if (event.type == Scrcpy::VideoEvent::CodecId) {
                m_decoder.open(event.codec);
            } else if (event.type == Scrcpy::VideoEvent::Size) {
                m_decoder.flush();
            } else if (event.type == Scrcpy::VideoEvent::Frame) {
                decoded |= m_decoder.decode(event, m_picture);
            }
        }
        if (!m_parser.error().isEmpty()) {
            m_socket.abort();
        } else if (decoded) {
            const int rotation = m_spec.value("rotation"_L1).toInt();
            QImage picture = rotation ? m_picture.transformed(QTransform().rotate(rotation)) : m_picture;
            if (m_spec.value("mirror"_L1).toBool()) {
                picture = std::move(picture).mirrored(true, false);
            }
            if (picture.size() != m_frameSize) {
                QImage frame(m_frameSize, QImage::Format_RGB32);
                frame.fill(Qt::black);
                const QImage scaled = picture.scaled(m_frameSize, Qt::KeepAspectRatio, Qt::FastTransformation);
                QPainter(&frame).drawImage((m_frameSize.width() - scaled.width()) / 2, (m_frameSize.height() - scaled.height()) / 2, scaled);
                picture = frame;
            }
            write(toYuyv(picture.convertToFormat(QImage::Format_RGB32)));
            m_lastFrame.start();
        }
    }

    QDBusInterface m_plugin;
    QJsonObject m_spec;
    std::vector<std::unique_ptr<Sink>> m_sinks;
    QSize m_frameSize;
    QElapsedTimer m_lastFrame;
    QElapsedTimer m_lastUse;
    QElapsedTimer m_failure;
    QString m_streamId;
    bool m_wasInUse = false;
    QLocalSocket m_socket;
    Scrcpy::VideoParser m_parser;
    VideoDecoder m_decoder;
    QImage m_picture;
};

const QString kSetupScript = uR"(
PATH=/usr/sbin:/sbin:/usr/bin:/bin:$PATH
printf '%s\n' 'options v4l2loopback devices=2 video_nr=40,41 card_label="Phone front camera,Phone back camera" exclusive_caps=1,1' > /etc/modprobe.d/kdeconnect-webcam.conf
echo v4l2loopback > /etc/modules-load.d/kdeconnect-webcam.conf
modprobe -r v4l2loopback 2>/dev/null
modprobe v4l2loopback && grep -qx 'Phone front camera' /sys/class/video4linux/*/name
)"_s;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCommandLineParser parser;
    parser.addOption({u"setup"_s, u"Set up the v4l2loopback devices (as root)"_s});
    parser.addOption({u"setup-script"_s, u"Print the shell script of --setup, to run it as root by other means"_s});
    parser.addOption({u"device"_s, u"Device id"_s, u"id"_s});
    parser.addOption({u"backend"_s, u"auto, v4l2loopback or pipewire"_s, u"name"_s, u"auto"_s});
    parser.addOption({u"cameras"_s, u"JSON: [{id, device, label, width, height, rotation, mirror}]"_s, u"json"_s});
    parser.process(app);
    if (parser.isSet(u"setup"_s)) {
        const QStringList command{u"pkexec"_s, u"sh"_s, u"-c"_s, kSetupScript};
        return QFile::exists(u"/.flatpak-info"_s) ? QProcess::execute(u"flatpak-spawn"_s, QStringList{u"--host"_s} + command) : QProcess::execute(command.first(), command.mid(1));
    }
    if (parser.isSet(u"setup-script"_s)) {
        QTextStream(stdout) << kSetupScript;
        return 0;
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM); // never outlive the daemon: the virtual cameras would stay busy

    const QString backend = parser.value(u"backend"_s);
    const QString deviceId = parser.value(u"device"_s);
    enum Attached { Done, NoSink, Refused };
    int pending = 0;
    for (const QJsonValue &value : QJsonDocument::fromJson(parser.value(u"cameras"_s).toUtf8()).array()) {
        const QJsonObject spec = value.toObject();
        QSize size(spec.value("width"_L1).toInt() & ~1, spec.value("height"_L1).toInt() & ~1);
        if (spec.value("rotation"_L1).toInt() % 180) {
            size.transpose();
        }
        if (size.width() < 160 || size.height() < 120) {
            continue;
        }
        auto attach = [=, &app](bool quiet) {
            std::vector<std::unique_ptr<Sink>> sinks;
            if (backend != "pipewire"_L1) {
                bool exists = false;
                if (auto v4l2 = V4l2Sink::open(spec.value("device"_L1).toString(), size.width(), size.height(), &exists, quiet)) {
                    sinks.push_back(std::move(v4l2));
                } else if (exists) {
                    return Refused;
                }
            }
            // PipeWire apps don't see v4l2loopback devices (exclusive_caps), so add a PipeWire camera too
#ifdef HAVE_PIPEWIRE
            if (!sinks.empty() || backend != "v4l2loopback"_L1) {
                if (auto pipeWire = std::make_unique<PipeWire>();
                    pipeWire->init(u"kdeconnect-webcam-%1-%2"_s.arg(deviceId, spec.value("id"_L1).toString()), spec.value("label"_L1).toString(), size)) {
                    sinks.push_back(std::move(pipeWire));
                }
            }
#endif
            if (sinks.empty()) {
                return NoSink;
            }
            new Camera(deviceId, spec, std::move(sinks), size, &app);
            return Done;
        };
        const Attached attached = attach(false);
        if (attached == Refused) {
            auto *retry = new QTimer(&app);
            QObject::connect(retry, &QTimer::timeout, retry, [retry, attach] {
                if (attach(true) != Refused) {
                    retry->deleteLater();
                }
            });
            retry->start(3000);
        }
        pending += attached != NoSink;
    }
    return pending ? app.exec() : 0;
}

#include "main.moc"
