#include "clipboardsync.h"
#include "backend/nvhttp.h"

#include <Limelight.h>

#include <QBuffer>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QQueue>
#include <QSet>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QUuid>

#include <algorithm>
#include <cstring>

#ifdef Q_OS_WIN32
#include <qt_windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <SDL_syswm.h>

#include "virtualfiles.h"

// Unlike qUncompress(), this can limit the size of the output
#include <QtZlib/zlib.h>
#endif

// These values must match Sunshine's
#define CLIPBOARD_SUPPORT_TEXT 0x1
#define CLIPBOARD_SUPPORT_FILES 0x2
#define CLIPBOARD_SUPPORT_IMAGES 0x4
#define CLIPBOARD_SUPPORT_COMPRESSION 0x8
#define CLIPBOARD_SUPPORT_DEFERRED_FILES 0x10
#define MAX_TEXT_SIZE (8 * 1024 * 1024)
#define MAX_IMAGE_SIZE (64 * 1024 * 1024)
#define MAX_IMAGE_PIXELS 100000000LL
#define MAX_CHUNK_SIZE (4 * 1024 * 1024)
#define MAX_ENTRIES 20000
#define MAX_OFFERS 4
#define MAX_DEFERRED_PATH_LENGTH 259

#define MIN_CHUNK_SIZE (64 * 1024)
#define MAX_COMPRESSED_BYTES_PER_SECOND (40.0 * 1000 * 1000)
#define MAX_COMPRESSION_BACKOFF 64
#define POLL_TIMEOUT_MS 30000
#define TRANSFER_TIMEOUT_MS 60000
#define RETRY_DELAY_MS 2000
#define WITHDRAW_TIMEOUT_MS 1500
#define CANCEL_GRACE_MS 2000
#define PROGRESS_DELAY_MS 700
#define PROGRESS_INTERVAL_MS 250
#define RESULT_DURATION_MS 3000
#define STAGING_MAX_AGE_SECS (24 * 60 * 60)
#define STAGING_KEEP_COUNT 2
#define RESERVED_DISK_SPACE (256LL * 1024 * 1024)

// Slows transfers down before they fill the network queues that the video stream shares
class ClipboardSync::RateLimiter
{
public:
    qint64 chunkSize() const
    {
        return std::clamp<qint64>((qint64)(m_BytesPerSecond / 5), MIN_CHUNK_SIZE, MAX_CHUNK_SIZE);
    }

    double bytesPerSecond() const
    {
        return m_BytesPerSecond;
    }

    // Returns the time to wait before sending the next chunk
    int update(qint64 bytes, qint64 elapsedMs, bool compressed)
    {
        const double previousBytesPerSecond = m_BytesPerSecond;
        const double seconds = std::max<qint64>(elapsedMs, 1) / 1000.0;

        uint32_t rtt, variance;
        if (LiGetEstimatedRttInfo(&rtt, &variance)) {
            m_BaseRtt = std::min(m_BaseRtt, rtt);
            if (rtt > m_BaseRtt + std::max(10U, m_BaseRtt / 2)) {
                m_BytesPerSecond *= 0.6;
            }
            else {
                m_BytesPerSecond *= 1.25;
            }
        }

        // Don't build up credit that the network can't deliver
        double limit = 2 * bytes / seconds;
        if (compressed) {
            // The time is mostly spent on compression, so it doesn't prove that the network is slower
            limit = std::max(limit, previousBytesPerSecond);
        }
        m_BytesPerSecond = std::min(m_BytesPerSecond, limit);
        m_BytesPerSecond = std::clamp(m_BytesPerSecond, 128.0 * 1024, 125.0 * 1000 * 1000);

        return (int)std::max(0.0, (bytes / m_BytesPerSecond - seconds) * 1000);
    }

private:
    double m_BytesPerSecond = 2.5 * 1000 * 1000;
    uint32_t m_BaseRtt = UINT32_MAX - 0xFFFF;
};

// Decides which chunks of a file are worth compressing
class ClipboardSync::CompressionPolicy
{
public:
    explicit CompressionPolicy(bool enabled) : m_Enabled(enabled) {}

    // Fast networks deliver the original data sooner than it can be compressed
    bool shouldCompress(const RateLimiter& limiter)
    {
        if (!m_Enabled || limiter.bytesPerSecond() >= MAX_COMPRESSED_BYTES_PER_SECOND) {
            return false;
        }
        if (m_SkippedChunks > 0) {
            m_SkippedChunks--;
            return false;
        }
        return true;
    }

    // Fills more of the time that a chunk may take when the previous one has been compressed well
    qint64 chunkSize(const RateLimiter& limiter) const
    {
        return std::min<qint64>((qint64)(limiter.chunkSize() * m_Ratio), MAX_CHUNK_SIZE);
    }

    void update(bool tried, qint64 originalBytes, qint64 sentBytes)
    {
        // Stay well below the actual ratio, because the next part of the file may not be compressible
        m_Ratio = std::clamp((double)originalBytes / sentBytes, 1.0, 4.0);
        if (!tried) {
            return;
        }
        if (sentBytes < originalBytes) {
            m_Backoff = 0;
        }
        else {
            // Most of these files are already compressed, so don't waste time on trying every chunk
            m_Backoff = std::clamp(m_Backoff * 2, 4, MAX_COMPRESSION_BACKOFF);
            m_SkippedChunks = m_Backoff;
        }
    }

private:
    bool m_Enabled;
    double m_Ratio = 1;
    int m_Backoff = 0;
    int m_SkippedChunks = 0;
};

// Tracks the progress of one file or image transfer
class ClipboardSync::Transfer
{
public:
    Transfer(ClipboardSync* parent, const char* verb, const char* noun, quint64 totalBytes)
        : m_Parent(parent), m_Verb(verb), m_Noun(noun), m_TotalBytes(totalBytes), m_DoneBytes(0), m_NextUpdateMs(PROGRESS_DELAY_MS)
    {
        m_Timer.start();
    }

    void advance(qint64 bytes)
    {
        m_DoneBytes += bytes;
        if (m_Timer.elapsed() >= m_NextUpdateMs) {
            m_NextUpdateMs = m_Timer.elapsed() + PROGRESS_INTERVAL_MS;

            // The overlay font only has ASCII characters, so we can't show file names
            const int percent = m_TotalBytes ? (int)(m_DoneBytes * 100.0 / m_TotalBytes) : 100;
            m_Parent->postStatus(QString("%1 copied %2: %3%\nCtrl+Alt+Shift+B to cancel")
                                     .arg(m_Verb, m_Noun).arg(percent).toUtf8(), 0);
        }
    }

    void finish(const char* message)
    {
        // Don't distract the user after transfers that were practically instant
        const bool quiet = message == nullptr && m_Timer.elapsed() < PROGRESS_DELAY_MS;
        const QByteArray text = message ? QByteArray(message) : "Ready to paste copied " + QByteArray(m_Noun);
        m_Parent->postStatus(quiet ? QByteArray() : text, RESULT_DURATION_MS);
    }

    void clear()
    {
        m_Parent->postStatus(QByteArray(), 0);
    }

private:
    ClipboardSync* m_Parent;
    const char* m_Verb;
    const char* m_Noun;
    quint64 m_TotalBytes;
    quint64 m_DoneBytes;
    qint64 m_NextUpdateMs;
    QElapsedTimer m_Timer;
};

static QByteArray clipboardRequest(NvHTTP& http, const QString& command, const QString& query,
                                   const QByteArray* body, int timeoutMs)
{
    QUrl url(http.m_BaseUrlHttps);
    url.setPath("/clipboard/" + command);
    url.setQuery(query);

    // Don't log these requests. They are too frequent to be useful.
    return http.openConnectionToByteArray(url, body, "application/octet-stream", timeoutMs, NvHTTP::NVLL_NONE);
}

// Returns an empty array if the data wouldn't be at least 10% smaller
static QByteArray compressChunk(const QByteArray& data)
{
#ifdef Q_OS_WIN32
    QByteArray compressed(data.size() - data.size() / 10, Qt::Uninitialized);
    uLongf size = (uLongf)compressed.size();
    if (compress2(reinterpret_cast<Bytef*>(compressed.data()), &size,
                  reinterpret_cast<const Bytef*>(data.constData()), (uLong)data.size(), Z_BEST_SPEED) == Z_OK &&
            size < (uLongf)data.size()) {
        compressed.truncate(size);
        return compressed;
    }
#else
    // Files are only transferred on Windows
    Q_UNUSED(data);
#endif
    return QByteArray();
}

// Returns an empty array if the data is damaged or doesn't have the expected size
static QByteArray decompressChunk(const QByteArray& data, qint64 expectedSize)
{
#ifdef Q_OS_WIN32
    QByteArray original((int)expectedSize, Qt::Uninitialized);
    uLongf size = (uLongf)expectedSize;
    if (uncompress(reinterpret_cast<Bytef*>(original.data()), &size,
                   reinterpret_cast<const Bytef*>(data.constData()), (uLong)data.size()) == Z_OK &&
            size == (uLongf)expectedSize) {
        return original;
    }
#else
    Q_UNUSED(data);
    Q_UNUSED(expectedSize);
#endif
    return QByteArray();
}

static const char* describeError(QNetworkReply::NetworkError error)
{
    switch (error) {
    case QNetworkReply::ContentConflictError:
        // Something else was copied in the meantime, so the user doesn't expect this content anymore
        return "";
    case QNetworkReply::UnknownContentError:
        return "Copied content exceeds the host's size limit";
    case QNetworkReply::UnknownServerError:
        return "Not enough disk space on the host for copied files";
    default:
        return "Unable to transfer copied content";
    }
}

// The following conversions take a while for large images, so they must not run on the main thread

static QByteArray dibToPng(const QByteArray& dib)
{
    // A bitmap file is a small header followed by the content of CF_DIB
    const auto readValue = [&dib](int offset, int size) {
        quint32 value = 0;
        for (int i = 0; i < size; i++) {
            value |= (quint32)(quint8)dib[offset + i] << (8 * i);
        }
        return value;
    };
    if (dib.size() < 40) {
        return QByteArray();
    }
    const quint32 headerSize = readValue(0, 4);
    const quint32 bitCount = readValue(14, 2);
    quint64 colors = readValue(32, 4);
    if (colors == 0 && bitCount <= 8) {
        colors = 1ULL << bitCount;
    }
    quint64 pixels = headerSize + colors * 4;
    if (headerSize == 40 && readValue(16, 4) == 3) {
        // Color masks (BI_BITFIELDS)
        pixels += 12;
    }
    if (headerSize < 40 || pixels >= (quint64)dib.size()) {
        return QByteArray();
    }

    QByteArray file("BM");
    const auto appendValue = [&file](quint32 value) {
        for (int i = 0; i < 4; i++) {
            file.append((char)(value >> (8 * i)));
        }
    };
    appendValue((quint32)(14 + dib.size()));
    appendValue(0);
    appendValue((quint32)(14 + pixels));
    file.append(dib);

    // Most applications leave the alpha channel of bitmaps uninitialized, so it has to be dropped
    const QImage image = QImage::fromData(file, "BMP").convertToFormat(QImage::Format_RGB32);
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    if (image.isNull() || !image.save(&buffer, "PNG", 80)) {
        return QByteArray();
    }
    return png;
}

static QByteArray pngToDib(QByteArray png)
{
    QBuffer buffer(&png);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer, "PNG");
    const QSize size = reader.size();
    if (size.isEmpty() || (qint64)size.width() * size.height() > MAX_IMAGE_PIXELS) {
        return QByteArray();
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    // We have already checked the size
    reader.setAllocationLimit(0);
#endif
    const QImage image = reader.read().convertToFormat(QImage::Format_ARGB32_Premultiplied);
    if (image.isNull()) {
        return QByteArray();
    }

    // BITMAPINFOHEADER of an uncompressed bitmap with 32 bits per pixel
    const quint32 header[] = {
        40, (quint32)image.width(), (quint32)image.height(), 1 | (32 << 16), 0,
        (quint32)(image.width() * image.height() * 4), 0, 0, 0, 0
    };
    QByteArray dib((int)(sizeof(header) + header[5]), Qt::Uninitialized);
    memcpy(dib.data(), header, sizeof(header));

    // The rows of bitmaps are stored from bottom to top
    auto* target = reinterpret_cast<quint32*>(dib.data() + sizeof(header));
    for (int y = image.height() - 1; y >= 0; y--) {
        const auto* source = reinterpret_cast<const quint32*>(image.constScanLine(y));
        for (int x = 0; x < image.width(); x++) {
            // Show transparent areas in white, because bitmaps don't reliably support transparency
            *target++ = source[x] + (255 - (source[x] >> 24)) * 0x01010101U;
        }
    }
    return dib;
}

class ClipboardSync::ReceiveThread : public QThread
{
public:
    explicit ReceiveThread(ClipboardSync* parent) : m_Parent(parent), m_Stop(false)
    {
        setObjectName("Clipboard Receive");
    }

    void stop()
    {
        {
            QMutexLocker locker(&m_Lock);
            m_Stop = true;
            m_Wake.wakeAll();
        }

        // This also exits the event loop of a pending request
        quit();
        wait();
    }

private:
    void run() override
    {
        NvHTTP http(m_Parent->m_Computer.data());
        http.setKeepAlive(true);

        cleanStagingDirectory();

        // The host doesn't send what was copied before we connected
        quint64 sequence = 0;
        while (!m_Stop) {
            QJsonObject state;
            try {
                state = QJsonDocument::fromJson(clipboardRequest(http, "state", QString("since=%1").arg(sequence),
                                                                 nullptr, POLL_TIMEOUT_MS)).object();
            } catch (const std::exception&) {
                // The host rejects us until our session is fully established
                sleepFor(RETRY_DELAY_MS);
                continue;
            }

            const quint64 newSequence = (quint64)state["seq"].toDouble();
            if (newSequence == 0) {
                sleepFor(RETRY_DELAY_MS);
                continue;
            }

            const bool changed = newSequence != sequence;
            sequence = newSequence;
            if (!changed || m_Stop) {
                continue;
            }

            const QString kind = state["kind"].toString();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Host clipboard changed: %s, %d files",
                        qPrintable(kind.isEmpty() ? QString("nothing new") : kind), (int)state["files"].toArray().size());
            if (kind == "text" && m_Parent->m_SyncText) {
                Content content;
                content.type = ContentType::Text;
                content.text = state["text"].toString();
                m_Parent->postContent(content, m_Parent->m_LocalGeneration);
            }
            else if (kind == "files" && m_Parent->m_SyncFiles) {
                receiveFiles(http, sequence, state["files"].toArray());
            }
            else if (kind == "image" && m_Parent->m_SyncImages) {
                downloadImage(http, sequence, state["size"].toDouble());
            }
            else if (kind == "too_large") {
                m_Parent->postStatus("Content copied on the host is too large to transfer", RESULT_DURATION_MS);
            }
        }
    }

    void downloadImage(NvHTTP& http, quint64 sequence, double size)
    {
        const quint64 generation = m_Parent->m_LocalGeneration;
        Transfer transfer(m_Parent, "Receiving", "image", (quint64)size);
        if (size < 1 || size > MAX_IMAGE_SIZE) {
            transfer.finish("Unable to transfer copied content");
            return;
        }

        Content content;
        content.type = ContentType::Image;
        QBuffer buffer(&content.png);
        buffer.open(QIODevice::WriteOnly);
        RateLimiter limiter;
        const char* error = downloadFile(http, sequence, 0, (quint64)size, buffer, generation, limiter, transfer, false);
        buffer.close();
        if (error == nullptr) {
            content.dib = pngToDib(content.png);
            if (content.dib.isEmpty()) {
                error = "Unable to transfer copied content";
            }
        }

        if (error == nullptr) {
            m_Parent->postContent(content, generation);
            transfer.finish(nullptr);
        }
        else if (error[0] != '\0') {
            transfer.finish(error);
        }
        else {
            transfer.clear();
        }
    }

    void receiveFiles(NvHTTP& http, quint64 sequence, const QJsonArray& files)
    {
        const quint64 generation = m_Parent->m_LocalGeneration;
        QVector<Entry> entries;
        quint64 totalBytes = 0;

        if (files.isEmpty() || files.size() > MAX_ENTRIES) {
            return;
        }
        for (const QJsonValue& value : files) {
            const QJsonObject file = value.toObject();
            const double size = file["size"].toDouble(-1);
            Entry entry;
            entry.path = file["path"].toString();
            entry.directory = file["dir"].toBool();
            if (!isSafeRelativePath(entry.path) || size < 0 || size > (double)(1LL << 53)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Rejecting unsafe file list from host clipboard");
                m_Parent->postStatus("Unable to transfer copied files", RESULT_DURATION_MS);
                return;
            }
            entry.size = entry.directory ? 0 : (quint64)size;
            totalBytes += entry.size;
            entries.append(entry);
        }

        if (m_Parent->m_DeferFiles && canDefer(entries)) {
            Content content;
            content.type = ContentType::HostFiles;
            content.hostFiles = entries;
            content.hostSequence = sequence;
            m_Parent->postContent(content, generation);
            return;
        }
        download(http, sequence, entries, totalBytes, generation);
    }

    void download(NvHTTP& http, quint64 sequence, const QVector<Entry>& entries, quint64 totalBytes, quint64 generation)
    {
        Transfer transfer(m_Parent, "Receiving", "files", totalBytes);
        const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
        QDir root(stagingRoot());
        if (!root.mkpath(id)) {
            transfer.finish("Unable to save copied files");
            return;
        }
        QDir directory(root.filePath(id));

        const char* error = nullptr;
        const QStorageInfo storage(directory);
        if (storage.isValid() && (quint64)std::max<qint64>(0, storage.bytesAvailable() - RESERVED_DISK_SPACE) < totalBytes) {
            error = "Not enough disk space for copied files";
        }

        RateLimiter limiter;
        QStringList topLevelPaths;
        for (int i = 0; i < entries.size() && error == nullptr; i++) {
            const Entry& entry = entries[i];
            const QString path = directory.filePath(entry.path);
            if (!entry.path.contains('/')) {
                topLevelPaths.append(path);
            }
            if (entry.directory) {
                if (!directory.mkpath(entry.path)) {
                    error = "Unable to save copied files";
                }
            }
            else {
                QFile file(path);
                if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
                    error = "Unable to save copied files";
                }
                else {
                    error = downloadFile(http, sequence, i, entry.size, file, generation, limiter, transfer,
                                         m_Parent->m_CompressFiles);
                    if (error == nullptr && !file.flush()) {
                        error = "Unable to save copied files";
                    }
                }
            }
        }

        if (error != nullptr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Receiving copied files stopped: %s", error[0] ? error : "canceled");
            directory.removeRecursively();
            if (error[0] != '\0') {
                transfer.finish(error);
            }
            else {
                transfer.clear();
            }
            return;
        }

        m_Published.enqueue(directory.path());
        while (m_Published.size() > STAGING_KEEP_COUNT) {
            QDir(m_Published.dequeue()).removeRecursively();
        }

        Content content;
        content.type = ContentType::Files;
        content.files = topLevelPaths;
        m_Parent->postContent(content, generation);
        transfer.finish(nullptr);
    }

    // Returns an error message, an empty string if the transfer was canceled, or nullptr on success
    const char* downloadFile(NvHTTP& http, quint64 sequence, int index, quint64 size, QIODevice& file,
                             quint64 generation, RateLimiter& limiter, Transfer& transfer, bool allowCompression)
    {
        CompressionPolicy compression(allowCompression);
        for (quint64 offset = 0; offset < size;) {
            if (m_Stop || m_Parent->m_LocalGeneration != generation) {
                return "";
            }

            QElapsedTimer timer;
            timer.start();
            const quint64 length = std::min<quint64>(compression.chunkSize(limiter), size - offset);
            const bool compress = compression.shouldCompress(limiter);
            QByteArray data;
            try {
                data = clipboardRequest(http, "file",
                                        QString("seq=%1&index=%2&offset=%3&length=%4").arg(sequence).arg(index).arg(offset).arg(length) +
                                            (compress ? "&compress=1" : ""),
                                        nullptr, TRANSFER_TIMEOUT_MS);
            } catch (const QtNetworkReplyException& e) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Host clipboard request failed: %s", e.what());
                return m_Stop ? "" : describeError(e.getError());
            }

            // The host only compresses data if that makes it smaller
            const qint64 receivedBytes = data.size();
            const bool compressed = compress && receivedBytes > 0 && (quint64)receivedBytes < length;
            if (compressed) {
                data = decompressChunk(data, length);
            }
            if ((quint64)data.size() != length) {
                return "Unable to transfer copied content";
            }
            if (file.write(data) != data.size()) {
                return "Unable to save copied files";
            }

            offset += length;
            transfer.advance(length);
            compression.update(compress, length, receivedBytes);
            sleepFor(limiter.update(receivedBytes, timer.elapsed(), compressed));
        }

        return nullptr;
    }

    static void cleanStagingDirectory()
    {
        const QDateTime oldest = QDateTime::currentDateTime().addSecs(-STAGING_MAX_AGE_SECS);
        const QFileInfoList directories = QDir(stagingRoot()).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
        for (const QFileInfo& directory : directories) {
            if (directory.lastModified() < oldest) {
                QDir(directory.filePath()).removeRecursively();
            }
        }
    }

    void sleepFor(int milliseconds)
    {
        QMutexLocker locker(&m_Lock);
        if (!m_Stop && milliseconds > 0) {
            m_Wake.wait(&m_Lock, milliseconds);
        }
    }

    ClipboardSync* m_Parent;
    QMutex m_Lock;
    QWaitCondition m_Wake;
    std::atomic<bool> m_Stop;
    QQueue<QString> m_Published;
};

// Downloads files from the host while they are being pasted on this PC
class ClipboardSync::PasteThread : public QThread
{
public:
    explicit PasteThread(ClipboardSync* parent) : m_Parent(parent), m_Stop(false)
    {
        setObjectName("Clipboard Paste");
    }

#ifdef Q_OS_WIN32
    // Replaces the content of the clipboard
    void offer(const QVector<Entry>& entries, quint64 sequence)
    {
        QVector<VirtualFiles::File> files;
        for (const Entry& entry : entries) {
            VirtualFiles::File file;
            file.path = entry.path;
            file.size = entry.size;
            file.directory = entry.directory;
            files.append(file);
        }

        // Applications may still paste from earlier offers. Offers must not be destroyed
        // with the lock held, because their threads could be waiting for it.
        QVector<std::shared_ptr<Offer>> finished;
        auto offer = std::make_shared<Offer>();
        offer->entries = entries;
        offer->sequence = sequence;
        const std::weak_ptr<Offer> weakOffer = offer;
        QMutexLocker locker(&m_Lock);
        offer->files.reset(new VirtualFiles(files, [this, weakOffer](quint32 request, int index, quint64 offset) {
            QMutexLocker locker(&m_Lock);
            m_Requests.enqueue({weakOffer, request, index, offset});
            m_Wake.wakeAll();
        }));

        for (int i = m_Offers.size() - 1; i >= 0; i--) {
            if (m_Offers[i]->files->isFinished()) {
                finished.append(m_Offers.takeAt(i));
            }
        }
        m_Offers.append(offer);
        locker.unlock();
    }

    void cancel()
    {
        QVector<std::shared_ptr<Offer>> offers;
        {
            QMutexLocker locker(&m_Lock);
            offers = m_Offers;
            m_Requests.clear();
        }
        for (const std::shared_ptr<Offer>& offer : offers) {
            offer->files->cancel();
        }
    }
#endif

    void stop()
    {
        {
            QMutexLocker locker(&m_Lock);
            m_Stop = true;
            m_Wake.wakeAll();
        }
        quit();
        wait();

#ifdef Q_OS_WIN32
        // This removes the files from the clipboard, because they can't be downloaded anymore
        QVector<std::shared_ptr<Offer>> offers;
        {
            QMutexLocker locker(&m_Lock);
            offers.swap(m_Offers);
        }
        offers.clear();
#endif
    }

private:
#ifdef Q_OS_WIN32
    struct Offer
    {
        QVector<Entry> entries;
        quint64 sequence;
        std::unique_ptr<VirtualFiles> files;
    };

    struct Request
    {
        std::weak_ptr<Offer> offer;
        quint32 id;
        int index;
        quint64 offset;
    };

    void run() override
    {
        NvHTTP http(m_Parent->m_Computer.data());
        http.setKeepAlive(true);

        RateLimiter limiter;
        CompressionPolicy compression(m_Parent->m_CompressFiles);
        quint64 lastSequence = 0;
        int lastIndex = -1;
        for (;;) {
            Request request;
            std::shared_ptr<Offer> offer;
            {
                QMutexLocker locker(&m_Lock);
                while (m_Requests.isEmpty() && !m_Stop) {
                    m_Wake.wait(&m_Lock);
                }
                if (m_Stop) {
                    return;
                }
                request = m_Requests.dequeue();
                offer = request.offer.lock();
            }
            if (!offer) {
                continue;
            }

            if (offer->sequence != lastSequence || request.index != lastIndex) {
                compression = CompressionPolicy(m_Parent->m_CompressFiles);
                lastSequence = offer->sequence;
                lastIndex = request.index;
            }
            QElapsedTimer timer;
            timer.start();
            qint64 receivedBytes = 0;
            bool compressed = false;
            const QByteArray data = download(http, *offer, request, limiter, compression, receivedBytes, compressed);
            offer->files->supply(request.id, data);
            if (!data.isEmpty()) {
                sleepFor(limiter.update(receivedBytes, timer.elapsed(), compressed));
            }
        }
    }

    // Returns an empty array on failure
    QByteArray download(NvHTTP& http, const Offer& offer, const Request& request, const RateLimiter& limiter,
                        CompressionPolicy& compression, qint64& receivedBytes, bool& compressed)
    {
        const quint64 length = std::min<quint64>(compression.chunkSize(limiter), offer.entries[request.index].size - request.offset);
        const bool compress = compression.shouldCompress(limiter);
        QByteArray data;
        try {
            data = clipboardRequest(http, "file",
                                    QString("seq=%1&index=%2&offset=%3&length=%4&paste=1").arg(offer.sequence)
                                        .arg(request.index).arg(request.offset).arg(length) + (compress ? "&compress=1" : ""),
                                    nullptr, TRANSFER_TIMEOUT_MS);
        } catch (const std::exception& e) {
            if (!m_Stop) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Unable to download a pasted file: %s", e.what());
            }
            return QByteArray();
        }

        // The host only compresses data if that makes it smaller
        receivedBytes = data.size();
        compressed = compress && receivedBytes > 0 && (quint64)receivedBytes < length;
        if (compressed) {
            data = decompressChunk(data, length);
        }
        if ((quint64)data.size() != length) {
            return QByteArray();
        }
        compression.update(compress, length, receivedBytes);
        return data;
    }

    void sleepFor(int milliseconds)
    {
        QMutexLocker locker(&m_Lock);
        const QDeadlineTimer deadline(milliseconds);
        while (!m_Stop && m_Wake.wait(&m_Lock, deadline)) {
            // New requests have to wait too
        }
    }

    QVector<std::shared_ptr<Offer>> m_Offers;
    QQueue<Request> m_Requests;
#endif

    ClipboardSync* m_Parent;
    QMutex m_Lock;
    QWaitCondition m_Wake;
    std::atomic<bool> m_Stop;
};

// Uploads local files while they are being pasted on the host
class ClipboardSync::ServeThread : public QThread
{
public:
    explicit ServeThread(ClipboardSync* parent) : m_Parent(parent), m_Stop(false), m_Version(0), m_CancelTime(0)
    {
        setObjectName("Clipboard Serve");
        m_Clock.start();
    }

    // Must be called after the host has accepted the files
    void add(const QString& id, const QVector<Entry>& entries)
    {
        QMutexLocker locker(&m_Lock);
        m_Offers.append({id, entries});
        if (m_Offers.size() > MAX_OFFERS) {
            m_Offers.removeFirst();
        }
        m_Version++;
        m_Wake.wakeAll();
    }

    void cancel()
    {
        m_CancelTime = m_Clock.elapsed();
    }

    void stop()
    {
        bool used;
        {
            QMutexLocker locker(&m_Lock);
            m_Stop = true;
            used = !m_Offers.isEmpty();
            m_Wake.wakeAll();
        }
        quit();
        wait();
        if (!used) {
            return;
        }

        // The files can't be pasted anymore. Requests need a thread with a working event loop,
        // and the host withdraws the files by itself later if it doesn't receive this one.
        const std::unique_ptr<QThread> thread(QThread::create([this]() {
            NvHTTP http(m_Parent->m_Computer.data());
            const QByteArray empty;
            try {
                clipboardRequest(http, "withdraw", QString(), &empty, WITHDRAW_TIMEOUT_MS);
            } catch (const std::exception& e) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Unable to withdraw copied files: %s", e.what());
            }
        }));
        thread->start();
        thread->wait();
    }

private:
    struct Offer
    {
        QString id;
        QVector<Entry> entries;
    };

    void run() override
    {
        NvHTTP http(m_Parent->m_Computer.data());
        http.setKeepAlive(true);

        RateLimiter limiter;
        CompressionPolicy compression(m_Parent->m_CompressFiles);
        QString lastFile;
        while (!m_Stop) {
            quint64 version;
            {
                QMutexLocker locker(&m_Lock);
                while (m_Offers.isEmpty() && !m_Stop) {
                    m_Wake.wait(&m_Lock);
                }
                version = m_Version;
            }
            if (m_Stop) {
                return;
            }

            QJsonObject request;
            try {
                request = QJsonDocument::fromJson(clipboardRequest(http, "pull", QString(), nullptr, POLL_TIMEOUT_MS)).object();
            } catch (const QtNetworkReplyException& e) {
                QMutexLocker locker(&m_Lock);
                if (e.getError() == QNetworkReply::ContentNotFoundError) {
                    // All files were replaced on the host's clipboard
                    if (version == m_Version) {
                        m_Offers.clear();
                    }
                }
                else if (!m_Stop) {
                    m_Wake.wait(&m_Lock, RETRY_DELAY_MS);
                }
                continue;
            }
            const QString id = request["offer"].toString();
            if (id.isEmpty()) {
                // Nothing was pasted for a while
                continue;
            }

            const QString file = id + "/" + QString::number(request["index"].toInt());
            if (file != lastFile) {
                compression = CompressionPolicy(m_Parent->m_CompressFiles);
                lastFile = file;
            }
            const qint64 startTime = m_Clock.elapsed();
            if (!isCanceled(startTime - CANCEL_GRACE_MS)) {
                sendChunk(http, id, request, limiter, compression);
            }
            if (isCanceled(startTime - CANCEL_GRACE_MS)) {
                m_CancelTime = 0;
                const QByteArray empty;
                try {
                    clipboardRequest(http, "cancel", "transfer=" + id, &empty, TRANSFER_TIMEOUT_MS);
                } catch (const std::exception& e) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Unable to cancel a paste: %s", e.what());
                }
            }
        }
    }

    // The user can only mean this paste if they canceled during or shortly before a request
    bool isCanceled(qint64 since) const
    {
        const qint64 time = m_CancelTime;
        return time != 0 && time >= since;
    }

    void sendChunk(NvHTTP& http, const QString& id, const QJsonObject& request, RateLimiter& limiter, CompressionPolicy& compression)
    {
        Entry entry;
        const int index = request["index"].toInt(-1);
        const quint64 offset = (quint64)request["offset"].toDouble();
        const quint64 length = (quint64)request["length"].toDouble();
        {
            QMutexLocker locker(&m_Lock);
            for (const Offer& offer : m_Offers) {
                if (offer.id == id && index >= 0 && index < offer.entries.size()) {
                    entry = offer.entries[index];
                }
            }
        }

        QElapsedTimer timer;
        timer.start();
        const QByteArray data = readChunk(entry, offset, std::min<quint64>(length, compression.chunkSize(limiter)));
        QString query = QString("offer=%1&request=%2").arg(id).arg((quint64)request["request"].toDouble());
        const bool compress = !data.isEmpty() && compression.shouldCompress(limiter);
        const QByteArray compressed = compress ? compressChunk(data) : QByteArray();
        if (data.isEmpty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "A copied file was changed or can't be read");
            query += "&failed=1";
        }
        else if (!compressed.isEmpty()) {
            query += QString("&size=%1").arg(data.size());
        }

        const QByteArray& sent = compressed.isEmpty() ? data : compressed;
        try {
            clipboardRequest(http, "supply", query, &sent, TRANSFER_TIMEOUT_MS);
        } catch (const QtNetworkReplyException& e) {
            // The host doesn't want the data anymore if the paste was canceled there
            if (!m_Stop && e.getError() != QNetworkReply::ContentNotFoundError) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Unable to upload a pasted file: %s", e.what());
                sleepFor(RETRY_DELAY_MS);
            }
            return;
        }
        if (!data.isEmpty()) {
            compression.update(compress, data.size(), sent.size());
            sleepFor(limiter.update(sent.size(), timer.elapsed(), !compressed.isEmpty()));
        }
    }

    // Returns an empty array on failure
    static QByteArray readChunk(const Entry& entry, quint64 offset, quint64 length)
    {
        // Never mix the content of different versions in one pasted file
        const QFileInfo info(entry.source);
        QFile file(entry.source);
        if (entry.source.isEmpty() || entry.directory || offset >= entry.size || (quint64)info.size() != entry.size ||
                info.lastModified() != entry.modified || !file.open(QIODevice::ReadOnly) || !file.seek(offset)) {
            return QByteArray();
        }
        return file.read(std::min(length, entry.size - offset));
    }

    void sleepFor(int milliseconds)
    {
        QMutexLocker locker(&m_Lock);
        const QDeadlineTimer deadline(milliseconds);
        while (!m_Stop && m_Wake.wait(&m_Lock, deadline)) {
            // New offers have to wait too
        }
    }

    ClipboardSync* m_Parent;
    QMutex m_Lock;
    QWaitCondition m_Wake;
    std::atomic<bool> m_Stop;
    QVector<Offer> m_Offers;
    quint64 m_Version;
    QElapsedTimer m_Clock;
    std::atomic<qint64> m_CancelTime;
};

class ClipboardSync::SendThread : public QThread
{
public:
    explicit SendThread(ClipboardSync* parent) : m_Parent(parent), m_Stop(false), m_HasContent(false), m_Generation(0)
    {
        setObjectName("Clipboard Send");
    }

    void submit(const Content& content, quint64 generation)
    {
        QMutexLocker locker(&m_Lock);
        m_Content = content;
        m_Generation = generation;
        m_HasContent = true;
        m_Wake.wakeAll();
    }

    void stop()
    {
        {
            QMutexLocker locker(&m_Lock);
            m_Stop = true;
            m_Wake.wakeAll();
        }
        quit();
        wait();
    }

private:
    void run() override
    {
        NvHTTP http(m_Parent->m_Computer.data());
        http.setKeepAlive(true);

        for (;;) {
            Content content;
            quint64 generation;
            {
                QMutexLocker locker(&m_Lock);
                while (!m_HasContent && !m_Stop) {
                    m_Wake.wait(&m_Lock);
                }
                if (m_Stop) {
                    return;
                }
                content = m_Content;
                generation = m_Generation;
                m_Content = Content();
                m_HasContent = false;
            }

            if (content.type == ContentType::Text) {
                sendText(http, content.text.toUtf8(), generation);
            }
            else if (content.type == ContentType::Files) {
                sendFiles(http, content.files, generation);
            }
            else if (content.type == ContentType::Image) {
                sendImage(http, content, generation);
            }
        }
    }

    bool isCanceled(quint64 generation) const
    {
        return m_Stop || m_Parent->m_LocalGeneration != generation;
    }

    void sendText(NvHTTP& http, const QByteArray& text, quint64 generation)
    {
        if (text.size() > MAX_TEXT_SIZE) {
            m_Parent->postStatus("Copied text is too large to transfer", RESULT_DURATION_MS);
            return;
        }

        // The host rejects us until our session is fully established
        for (int attempt = 0; attempt < 5 && !isCanceled(generation); attempt++) {
            try {
                clipboardRequest(http, "text", QString(), &text, TRANSFER_TIMEOUT_MS);
                return;
            } catch (const std::exception& e) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Unable to send clipboard text: %s", e.what());
                sleepFor(RETRY_DELAY_MS);
            }
        }
    }

    void sendImage(NvHTTP& http, const Content& content, quint64 generation)
    {
        Entry entry;
        entry.data = content.png.isEmpty() ? dibToPng(content.dib) : content.png;
        entry.size = entry.data.size();
        if (entry.size == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Ignoring a copied image with an unsupported format");
            return;
        }
        if (entry.size > MAX_IMAGE_SIZE) {
            m_Parent->postStatus("Copied image is too large to transfer", RESULT_DURATION_MS);
            return;
        }

        QJsonObject image;
        image["size"] = (qint64)entry.size;
        QJsonObject offer;
        offer["image"] = image;
        Transfer transfer(m_Parent, "Sending", "image", entry.size);
        sendEntries(http, offer, {entry}, generation, transfer);
    }

    void sendFiles(NvHTTP& http, const QStringList& files, quint64 generation)
    {
        QVector<Entry> entries;
        QSet<QString> names;
        for (const QString& file : files) {
            const QFileInfo info(file);
            if (info.fileName().isEmpty()) {
                // Drives can't be transferred
                continue;
            }

            QString name = info.fileName();
            for (int number = 2; names.contains(name.toLower()); number++) {
                const QString suffix = info.completeBaseName().isEmpty() || info.suffix().isEmpty() ? QString() : "." + info.suffix();
                name = QString("%1 (%2)%3").arg(info.fileName().chopped(suffix.size())).arg(number).arg(suffix);
            }
            names.insert(name.toLower());

            if (!addEntry(info, name, entries, generation)) {
                if (!isCanceled(generation)) {
                    m_Parent->postStatus("Too many files were copied to transfer", RESULT_DURATION_MS);
                }
                return;
            }
        }
        if (entries.isEmpty()) {
            return;
        }

        QJsonArray list;
        quint64 totalBytes = 0;
        for (const Entry& entry : entries) {
            QJsonObject object;
            object["path"] = entry.path;
            object["size"] = (qint64)entry.size;
            object["dir"] = entry.directory;
            list.append(object);
            totalBytes += entry.size;
        }
        QJsonObject offer;
        offer["files"] = list;

        const bool defer = m_Parent->m_DeferFiles && canDefer(entries);
        Transfer transfer(m_Parent, "Sending", "files", totalBytes);
        if (!defer) {
            sendEntries(http, offer, entries, generation, transfer);
            return;
        }
        const QString id = sendOffer(http, offer, "paste=1", generation, transfer);
        if (!id.isEmpty()) {
            m_Parent->m_ServeThread->add(id, entries);
        }
    }

    // Returns the ID chosen by the host, or an empty string on failure
    QString sendOffer(NvHTTP& http, const QJsonObject& offer, const QString& query, quint64 generation, Transfer& transfer)
    {
        const QByteArray body = QJsonDocument(offer).toJson(QJsonDocument::Compact);
        QString id;
        for (int attempt = 0; id.isEmpty(); attempt++) {
            if (isCanceled(generation)) {
                return QString();
            }
            try {
                id = QString::fromLatin1(clipboardRequest(http, "offer", query, &body, TRANSFER_TIMEOUT_MS));
                if (id.isEmpty()) {
                    transfer.finish("Unable to transfer copied content");
                    return QString();
                }
            } catch (const QtNetworkReplyException& e) {
                // The host rejects us until our session is fully established
                if (e.getError() == QNetworkReply::ContentAccessDenied && attempt < 5) {
                    sleepFor(RETRY_DELAY_MS);
                    continue;
                }
                transfer.finish(describeError(e.getError()));
                return QString();
            }
        }
        return id;
    }

    void sendEntries(NvHTTP& http, const QJsonObject& offer, const QVector<Entry>& entries,
                     quint64 generation, Transfer& transfer)
    {
        const QString id = sendOffer(http, offer, QString(), generation, transfer);
        if (id.isEmpty()) {
            return;
        }

        const char* error = sendContent(http, id, entries, generation, transfer);
        if (error == nullptr) {
            transfer.finish(nullptr);
            return;
        }

        const QByteArray empty;
        try {
            if (!m_Stop) {
                clipboardRequest(http, "cancel", "transfer=" + id, &empty, TRANSFER_TIMEOUT_MS);
            }
        } catch (const std::exception&) {
            // The host discards failed and abandoned transfers by itself
        }
        if (error[0] != '\0') {
            transfer.finish(error);
        }
        else {
            transfer.clear();
        }
    }

    // Returns an error message, an empty string if the transfer was canceled, or nullptr on success
    const char* sendContent(NvHTTP& http, const QString& id, const QVector<Entry>& entries,
                            quint64 generation, Transfer& transfer)
    {
        RateLimiter limiter;
        try {
            for (int i = 0; i < entries.size(); i++) {
                const Entry& entry = entries[i];
                if (entry.size == 0) {
                    continue;
                }

                QFile sourceFile(entry.source);
                QBuffer sourceBuffer;
                sourceBuffer.setData(entry.data);
                QIODevice& file = entry.source.isEmpty() ? static_cast<QIODevice&>(sourceBuffer) : sourceFile;
                if (!file.open(QIODevice::ReadOnly)) {
                    return "Unable to read copied files";
                }
                // Images are already compressed
                CompressionPolicy compression(m_Parent->m_CompressFiles && !entry.source.isEmpty());
                for (quint64 offset = 0; offset < entry.size;) {
                    if (isCanceled(generation)) {
                        return "";
                    }

                    QElapsedTimer timer;
                    timer.start();
                    const QByteArray data = file.read(std::min<quint64>(compression.chunkSize(limiter), entry.size - offset));
                    if (data.isEmpty()) {
                        return "Unable to read copied files";
                    }
                    QString query = QString("transfer=%1&index=%2&offset=%3").arg(id).arg(i).arg(offset);
                    const bool compress = compression.shouldCompress(limiter);
                    const QByteArray compressed = compress ? compressChunk(data) : QByteArray();
                    if (!compressed.isEmpty()) {
                        query += QString("&size=%1").arg(data.size());
                    }
                    const QByteArray& sent = compressed.isEmpty() ? data : compressed;
                    clipboardRequest(http, "chunk", query, &sent, TRANSFER_TIMEOUT_MS);
                    offset += data.size();
                    transfer.advance(data.size());
                    compression.update(compress, data.size(), sent.size());
                    sleepFor(limiter.update(sent.size(), timer.elapsed(), !compressed.isEmpty()));
                }
            }

            if (isCanceled(generation)) {
                return "";
            }
            const QByteArray empty;
            clipboardRequest(http, "commit", "transfer=" + id, &empty, TRANSFER_TIMEOUT_MS);
            return nullptr;
        } catch (const QtNetworkReplyException& e) {
            return isCanceled(generation) ? "" : describeError(e.getError());
        }
    }

    // Returns false if there are too many files or the transfer was canceled
    bool addEntry(const QFileInfo& info, const QString& path, QVector<Entry>& entries, quint64 generation) const
    {
        if (isCanceled(generation)) {
            return false;
        }
        if (!isSafeRelativePath(path)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Skipping a copied file whose name can't be transferred");
            return true;
        }
        if (!info.isDir() && !info.isFile()) {
            return true;
        }
        if (entries.size() >= MAX_ENTRIES) {
            return false;
        }

        Entry entry;
        entry.path = path;
        entry.directory = info.isDir();
        entry.size = entry.directory ? 0 : info.size();
        entry.source = info.filePath();
        entry.modified = info.lastModified();
        entries.append(entry);

        if (entry.directory) {
            const QFileInfoList children = QDir(info.filePath()).entryInfoList(
                QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
            for (const QFileInfo& child : children) {
                // Links could lead to endless recursion
                bool link = child.isSymLink();
#if QT_VERSION >= QT_VERSION_CHECK(6, 4, 0)
                // Windows shortcuts are ordinary files
                link = child.isSymbolicLink() || child.isJunction();
#endif
                if (!link && !addEntry(child, path + "/" + child.fileName(), entries, generation)) {
                    return false;
                }
            }
        }
        return true;
    }

    void sleepFor(int milliseconds)
    {
        QMutexLocker locker(&m_Lock);
        if (!m_Stop && !m_HasContent && milliseconds > 0) {
            m_Wake.wait(&m_Lock, milliseconds);
        }
    }

    ClipboardSync* m_Parent;
    QMutex m_Lock;
    QWaitCondition m_Wake;
    std::atomic<bool> m_Stop;
    bool m_HasContent;
    Content m_Content;
    quint64 m_Generation;
};

std::unique_ptr<ClipboardSync> ClipboardSync::create(const QSharedPointer<NvComputer>& computer,
                                                     const StreamingPreferences& preferences,
                                                     SDL_Window* window)
{
    int support;
    {
        QReadLocker locker(&computer->lock);
        support = computer->clipboardSupport;
    }

    const bool syncText = preferences.clipboardSyncText && (support & CLIPBOARD_SUPPORT_TEXT);
#ifdef Q_OS_WIN32
    const bool syncImages = preferences.clipboardSyncText && (support & CLIPBOARD_SUPPORT_IMAGES);
    const bool syncFiles = preferences.clipboardSyncFiles && (support & CLIPBOARD_SUPPORT_FILES);
#else
    // SDL can't put images or files on the clipboard
    const bool syncImages = false;
    const bool syncFiles = false;
#endif
    const bool compressFiles = syncFiles && (support & CLIPBOARD_SUPPORT_COMPRESSION);

    const bool deferFiles = syncFiles && preferences.clipboardDeferFiles && (support & CLIPBOARD_SUPPORT_DEFERRED_FILES);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Clipboard synchronization: text %s, images %s, files %s, compression %s",
                syncText ? "on" : "off", syncImages ? "on" : "off", deferFiles ? "when pasted" : syncFiles ? "on" : "off", compressFiles ? "on" : "off");
    if (!syncText && !syncImages && !syncFiles) {
        return nullptr;
    }
    return std::unique_ptr<ClipboardSync>(new ClipboardSync(computer, syncText, syncImages, syncFiles, compressFiles, deferFiles, window));
}

ClipboardSync::ClipboardSync(const QSharedPointer<NvComputer>& computer, bool syncText, bool syncImages, bool syncFiles,
                             bool compressFiles, bool deferFiles, SDL_Window* window)
    : m_Computer(computer),
      m_SyncText(syncText),
      m_SyncImages(syncImages),
      m_SyncFiles(syncFiles),
      m_CompressFiles(compressFiles),
      m_DeferFiles(deferFiles),
      m_Window(window),
      m_Focused(SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS),
      m_InitialClipboardId(0),
      m_LastClipboardId(0),
      m_ClipboardUpdates(1),
      m_StatusExpiry(0),
      m_LocalGeneration(0),
      m_HasPendingContent(false),
      m_PendingGeneration(0),
      m_HasPendingStatus(false),
      m_PendingStatusDurationMs(0),
      m_SendThread(new SendThread(this)),
      m_ReceiveThread(new ReceiveThread(this))
{
    m_InitialClipboardId = clipboardId();

    // The other threads use these ones
    if (m_DeferFiles) {
        m_PasteThread.reset(new PasteThread(this));
        m_ServeThread.reset(new ServeThread(this));
        m_PasteThread->start(QThread::LowPriority);
        m_ServeThread->start(QThread::LowPriority);
    }

    // Transfers must not compete with decoding and rendering
    m_SendThread->start(QThread::LowPriority);
    m_ReceiveThread->start(QThread::LowPriority);
}

ClipboardSync::~ClipboardSync()
{
    m_SendThread->stop();
    m_ReceiveThread->stop();
    if (m_DeferFiles) {
        m_PasteThread->stop();
        m_ServeThread->stop();
    }
}

void ClipboardSync::notifyFocusGained()
{
    m_Focused = true;
    checkLocalClipboard();
}

void ClipboardSync::notifyFocusLost()
{
    m_Focused = false;
}

void ClipboardSync::notifyClipboardUpdate()
{
    m_ClipboardUpdates++;
    checkLocalClipboard();
}

void ClipboardSync::checkLocalClipboard()
{
    // Anything copied while the user works in other windows stays private
    // until they come back to the stream.
    if (!m_Focused) {
        return;
    }

    const quint64 id = clipboardId();
    if (id == m_LastClipboardId) {
        return;
    }
    m_LastClipboardId = id;

    // Content from an earlier session is still useful to this host, but content that
    // is synchronized during this session must not be sent back.
    const bool copiedBeforeStream = id == m_InitialClipboardId;
    const Content content = readClipboard(copiedBeforeStream);
    if (content.type == ContentType::None || (content.type == ContentType::Text && content.text == m_LastReceivedText)) {
        return;
    }

    // Files are transferred immediately, so files that were copied before this session
    // would be transferred again whenever the user connects.
    if (copiedBeforeStream && content.type == ContentType::Files) {
        return;
    }

    const quint64 generation = ++m_LocalGeneration;
    m_LastReceivedText.clear();
    if (content.type == ContentType::TooLarge) {
        postStatus("Copied content is too large to transfer", RESULT_DURATION_MS);
    }
    else if (content.type == ContentType::Text ? m_SyncText :
             content.type == ContentType::Image ? m_SyncImages : m_SyncFiles) {
        m_SendThread->submit(content, generation);
    }
}

void ClipboardSync::cancelTransfer()
{
    ++m_LocalGeneration;
#ifdef Q_OS_WIN32
    if (m_DeferFiles) {
        m_PasteThread->cancel();
        m_ServeThread->cancel();
    }
#endif
}

bool ClipboardSync::handleEvent()
{
    bool hasContent, hasStatus;
    Content content;
    quint64 generation;
    QByteArray status;
    int statusDurationMs;
    {
        QMutexLocker locker(&m_PendingLock);
        hasContent = m_HasPendingContent;
        content = m_PendingContent;
        generation = m_PendingGeneration;
        hasStatus = m_HasPendingStatus;
        status = m_PendingStatus;
        statusDurationMs = m_PendingStatusDurationMs;
        m_HasPendingContent = m_HasPendingStatus = false;
        m_PendingContent = Content();
    }

    // Notice local copies that we haven't been told about yet, because they are newer
    if (hasContent) {
        checkLocalClipboard();
#ifndef Q_OS_WIN32
        // Windows hosts use CRLF line endings
        content.text.replace("\r\n", "\n");
#endif
    }
    if (hasContent && generation == m_LocalGeneration) {
#ifdef Q_OS_WIN32
        if (content.type == ContentType::HostFiles) {
            // Another thread changes the clipboard. We ignore that change like any other synchronized content.
            m_PasteThread->offer(content.hostFiles, content.hostSequence);
            ++m_LocalGeneration;
            m_LastReceivedText.clear();
        }
        else
#endif
        if (writeClipboard(content)) {
            // The host's content replaces anything that we were still sending
            ++m_LocalGeneration;
            m_LastClipboardId = clipboardId();
            m_LastReceivedText = content.text;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Unable to update the clipboard");
        }
    }

    if (!hasStatus) {
        return false;
    }
    m_StatusExpiry = statusDurationMs ? std::max<Uint32>(1, SDL_GetTicks() + statusDurationMs) : 0;
    const bool changed = m_StatusText != status;
    m_StatusText = status;
    return changed;
}

bool ClipboardSync::handleTick()
{
    if (m_StatusExpiry == 0 || !SDL_TICKS_PASSED(SDL_GetTicks(), m_StatusExpiry)) {
        return false;
    }
    m_StatusExpiry = 0;
    const bool changed = !m_StatusText.isEmpty();
    m_StatusText.clear();
    return changed;
}

void ClipboardSync::postContent(const Content& content, quint64 generation)
{
    {
        QMutexLocker locker(&m_PendingLock);
        m_PendingContent = content;
        m_PendingGeneration = generation;
        m_HasPendingContent = true;
    }
    pushEvent();
}

void ClipboardSync::postStatus(const QByteArray& text, int durationMs)
{
    {
        QMutexLocker locker(&m_PendingLock);
        m_PendingStatus = text;
        m_PendingStatusDurationMs = durationMs;
        m_HasPendingStatus = true;
    }
    pushEvent();
}

void ClipboardSync::pushEvent()
{
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_CLIPBOARD_SYNC;
    SDL_PushEvent(&event);
}

QString ClipboardSync::stagingRoot()
{
    return QStandardPaths::writableLocation(QStandardPaths::TempLocation) + "/MoonlightClipboard";
}

bool ClipboardSync::canDefer(const QVector<Entry>& entries)
{
    // Windows has a lower limit for the paths of files that aren't on the disk
    return std::all_of(entries.begin(), entries.end(), [](const Entry& entry) {
        return entry.path.size() <= MAX_DEFERRED_PATH_LENGTH;
    });
}

bool ClipboardSync::isSafeRelativePath(const QString& path)
{
    if (path.isEmpty() || path.toUtf8().size() > 1024) {
        return false;
    }

    static const QSet<QString> reservedNames = {"con", "prn", "aux", "nul", "conin$", "conout$"};
    static const QString reservedDigits = QString::fromUtf8("0123456789\xC2\xB9\xC2\xB2\xC2\xB3");
    for (const QString& component : path.split('/')) {
        if (component.isEmpty() || component.toUtf8().size() > 255 || component.endsWith('.') || component.endsWith(' ')) {
            return false;
        }
        for (const QChar c : component) {
            if (c.unicode() < 0x20 || QString("<>:\"\\|?*").contains(c)) {
                return false;
            }
        }

        // Windows maps these names to devices, even if they have an extension
        const QString stem = component.section('.', 0, 0).trimmed().toLower();
        if (reservedNames.contains(stem) ||
                (stem.size() == 4 && (stem.startsWith("com") || stem.startsWith("lpt")) && reservedDigits.contains(stem[3]))) {
            return false;
        }
    }
    return true;
}

#ifdef Q_OS_WIN32

namespace {

class ClipboardLock
{
public:
    explicit ClipboardLock(HWND window) : m_Open(false)
    {
        // Other applications may have the clipboard open for a moment
        for (int attempt = 0; attempt < 10 && !m_Open; attempt++) {
            if (attempt > 0) {
                Sleep(5);
            }
            m_Open = OpenClipboard(window);
        }
    }

    ~ClipboardLock()
    {
        if (m_Open) {
            CloseClipboard();
        }
    }

    explicit operator bool() const
    {
        return m_Open;
    }

private:
    bool m_Open;
};

}

static UINT synchronizedFormat()
{
    // Sunshine marks its content with the same format
    static const UINT format = RegisterClipboardFormatW(L"MoonlightClipboardSync");
    return format;
}

static bool isFlagCleared(const wchar_t* name)
{
    const UINT format = RegisterClipboardFormatW(name);
    const HANDLE memory = IsClipboardFormatAvailable(format) ? GetClipboardData(format) : nullptr;
    if (memory == nullptr || GlobalSize(memory) < sizeof(DWORD)) {
        return false;
    }
    DWORD value = 1;
    if (const void* data = GlobalLock(memory)) {
        memcpy(&value, data, sizeof(value));
        GlobalUnlock(memory);
    }
    return value == 0;
}

static bool setClipboardData(UINT format, const void* data, size_t size)
{
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (memory == nullptr) {
        return false;
    }
    if (void* target = GlobalLock(memory)) {
        memcpy(target, data, size);
        GlobalUnlock(memory);
        if (SetClipboardData(format, memory) != nullptr) {
            // The clipboard owns the memory now
            return true;
        }
    }
    GlobalFree(memory);
    return false;
}

static UINT pngFormat()
{
    // Browsers and image editors use this format
    static const UINT format = RegisterClipboardFormatW(L"PNG");
    return format;
}

// Returns false if the data exceeds the limit
static bool getClipboardData(UINT format, size_t limit, QByteArray& data)
{
    const HANDLE memory = IsClipboardFormatAvailable(format) ? GetClipboardData(format) : nullptr;
    if (memory == nullptr) {
        return true;
    }
    const size_t size = GlobalSize(memory);
    if (size > limit) {
        return false;
    }
    if (const void* source = GlobalLock(memory)) {
        data = QByteArray((const char*)source, (int)size);
        GlobalUnlock(memory);
    }
    return true;
}

static HWND nativeWindow(SDL_Window* window)
{
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    return SDL_GetWindowWMInfo(window, &info) ? info.info.win.window : nullptr;
}

quint64 ClipboardSync::clipboardId() const
{
    return GetClipboardSequenceNumber();
}

ClipboardSync::Content ClipboardSync::readClipboard(bool allowSynchronized) const
{
    Content content;
    ClipboardLock lock(nativeWindow(m_Window));
    if (!lock || (!allowSynchronized && IsClipboardFormatAvailable(synchronizedFormat()))) {
        return content;
    }

    // Password managers use these formats to keep secrets out of clipboard tools
    if (IsClipboardFormatAvailable(RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing")) ||
            IsClipboardFormatAvailable(RegisterClipboardFormatW(L"Clipboard Viewer Ignore")) ||
            isFlagCleared(L"CanIncludeInClipboardHistory") ||
            isFlagCleared(L"CanUploadToCloudClipboard")) {
        return content;
    }

    if (const HDROP drop = (HDROP)GetClipboardData(CF_HDROP)) {
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; i++) {
            std::wstring file(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
            file.resize(DragQueryFileW(drop, i, &file[0], (UINT)file.size()));
            content.files.append(QDir::fromNativeSeparators(QString::fromStdWString(file)));
        }
        content.type = content.files.isEmpty() ? ContentType::None : ContentType::Files;
        return content;
    }

    if (const HANDLE memory = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* text = (const wchar_t*)GlobalLock(memory)) {
            const size_t length = wcsnlen(text, GlobalSize(memory) / sizeof(wchar_t));
            if (length > MAX_TEXT_SIZE) {
                content.type = ContentType::TooLarge;
            }
            else if (length > 0) {
                content.type = ContentType::Text;
                content.text = QString::fromWCharArray(text, (int)length);
            }
            GlobalUnlock(memory);
        }
    }

    // Don't copy large images if we can't use them
    if (content.type == ContentType::None && m_SyncImages) {
        if (!getClipboardData(pngFormat(), MAX_IMAGE_SIZE, content.png) ||
                (content.png.isEmpty() && !getClipboardData(CF_DIB, MAX_IMAGE_PIXELS * 4 + 1024, content.dib))) {
            content.type = ContentType::TooLarge;
        }
        else if (!content.png.isEmpty() || !content.dib.isEmpty()) {
            content.type = ContentType::Image;
        }
    }
    return content;
}

bool ClipboardSync::writeClipboard(const Content& content)
{
    ClipboardLock lock(nativeWindow(m_Window));
    if (!lock || !EmptyClipboard()) {
        return false;
    }

    bool written;
    if (content.type == ContentType::Files) {
        // CF_HDROP is a header followed by null-terminated paths and a final terminator
        std::wstring paths;
        for (const QString& file : content.files) {
            paths += QDir::toNativeSeparators(file).toStdWString();
            paths += L'\0';
        }
        paths += L'\0';

        DROPFILES header = {};
        header.pFiles = sizeof(header);
        header.fWide = TRUE;
        QByteArray data((const char*)&header, sizeof(header));
        data.append((const char*)paths.data(), (int)(paths.size() * sizeof(wchar_t)));

        // Without this effect, pasting could move the files out of the transfer directory
        const DWORD effect = DROPEFFECT_COPY;
        written = setClipboardData(CF_HDROP, data.constData(), data.size()) &&
                setClipboardData(RegisterClipboardFormatW(L"Preferred DropEffect"), &effect, sizeof(effect));
    }
    else if (content.type == ContentType::Image) {
        written = setClipboardData(pngFormat(), content.png.constData(), content.png.size()) &&
                setClipboardData(CF_DIB, content.dib.constData(), content.dib.size());
    }
    else {
        const std::wstring text = content.text.toStdWString();
        written = setClipboardData(CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
    }

    const char marker = 1;
    return written && setClipboardData(synchronizedFormat(), &marker, sizeof(marker));
}

#else

quint64 ClipboardSync::clipboardId() const
{
    return m_ClipboardUpdates;
}

ClipboardSync::Content ClipboardSync::readClipboard(bool) const
{
    Content content;
    if (!SDL_HasClipboardText()) {
        return content;
    }
    if (char* text = SDL_GetClipboardText()) {
        content.text = QString::fromUtf8(text);
        content.type = content.text.isEmpty() ? ContentType::None : ContentType::Text;
        SDL_free(text);
    }
    return content;
}

bool ClipboardSync::writeClipboard(const Content& content)
{
    return SDL_SetClipboardText(content.text.toUtf8().constData()) == 0;
}

#endif
