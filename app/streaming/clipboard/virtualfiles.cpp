#include "virtualfiles.h"
#include "SDL_compat.h"

#include <QMap>
#include <QMutex>
#include <QQueue>
#include <QSemaphore>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>

#include <qt_windows.h>
#include <ole2.h>
#include <shlobj.h>
#include <shldisp.h>

#define WM_OFFER_STOP (WM_APP + 1)
#define OFFER_CHECK_INTERVAL_MS 500
#define OFFER_ATTEMPTS 20
#define OFFER_RETRY_DELAY_MS 25

// Chunks loaded ahead for each file that is being read
#define BUFFERED_CHUNKS 2

// State of one file that is being read
class VirtualFiles::Channel
{
public:
    Channel(int index, quint64 size) : index(index), size(size), changed(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

    ~Channel()
    {
        CloseHandle(changed);
    }

    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    const int index;
    const quint64 size;
    HANDLE changed;             // Signaled when data arrives or reading fails

    // Protected by the lock of the source
    quint64 position = 0;       // Next byte that the application reads
    quint64 fetched = 0;        // Next byte to request
    QQueue<QByteArray> chunks;  // Data between both positions
    int consumed = 0;           // Bytes already read from the first chunk
    quint32 pending = 0;        // Unanswered request, or zero
    bool failed = false;
    bool canceled = false;
};

// State shared with the COM objects, which applications can keep longer than the offer exists
class VirtualFiles::Source
{
public:
    Source(const QVector<File>& files, const RequestCallback& callback) : files(files), m_Callback(callback) {}

    // Returns nullptr if the paste was canceled
    std::shared_ptr<Channel> open(int index)
    {
        QMutexLocker locker(&m_Lock);
        if (m_Stopped || m_Canceled) {
            return nullptr;
        }
        auto channel = std::make_shared<Channel>(index, files[index].size);
        m_Channels.erase(std::remove_if(m_Channels.begin(), m_Channels.end(), [](const std::weak_ptr<Channel>& other) {
            return other.expired();
        }), m_Channels.end());
        m_Channels.push_back(channel);
        return channel;
    }

    void close(Channel& channel)
    {
        QMutexLocker locker(&m_Lock);
        reset(channel, channel.position);
    }

    bool isInUse()
    {
        QMutexLocker locker(&m_Lock);
        return std::any_of(m_Channels.begin(), m_Channels.end(), [](const std::weak_ptr<Channel>& channel) {
            return !channel.expired();
        });
    }

    // Waits for data when necessary. Reads less than the requested length only at the end of the file.
    HRESULT read(Channel& channel, char* target, size_t length, size_t& read)
    {
        read = 0;
        for (;;) {
            quint32 request;
            quint64 offset;
            bool done;
            {
                QMutexLocker locker(&m_Lock);
                if (m_Stopped || channel.canceled) {
                    return HRESULT_FROM_WIN32(ERROR_CANCELLED);
                }
                while (read < length && !channel.chunks.isEmpty()) {
                    const QByteArray& chunk = channel.chunks.head();
                    const size_t count = std::min<size_t>(length - read, chunk.size() - channel.consumed);
                    memcpy(target + read, chunk.constData() + channel.consumed, count);
                    read += count;
                    channel.consumed += (int)count;
                    channel.position += count;
                    if (channel.consumed == chunk.size()) {
                        channel.chunks.dequeue();
                        channel.consumed = 0;
                    }
                }
                done = read == length || channel.position >= channel.size;
                if (!done && channel.failed) {
                    return STG_E_READFAULT;
                }
                request = nextRequest(channel, offset);
                if (!done) {
                    ResetEvent(channel.changed);
                }
            }
            if (request != 0) {
                m_Callback(request, channel.index, offset);
            }
            if (done) {
                return S_OK;
            }

            // Keep answering other applications, because they all share this thread
            DWORD signaled;
            if (FAILED(CoWaitForMultipleHandles(COWAIT_DISPATCH_CALLS | COWAIT_DISPATCH_WINDOW_MESSAGES,
                                                INFINITE, 1, &channel.changed, &signaled))) {
                WaitForSingleObject(channel.changed, INFINITE);
            }
        }
    }

    void seek(Channel& channel, quint64 position)
    {
        QMutexLocker locker(&m_Lock);
        if (position != channel.position) {
            reset(channel, position);
        }
    }

    quint64 position(const Channel& channel)
    {
        QMutexLocker locker(&m_Lock);
        return channel.position;
    }

    void supply(quint32 id, const QByteArray& data)
    {
        quint32 request = 0;
        quint64 offset = 0;
        int index = 0;
        {
            QMutexLocker locker(&m_Lock);
            const std::shared_ptr<Channel> channel = m_Requests.take(id).lock();
            if (!channel) {
                // Nobody wants the data anymore
                return;
            }
            channel->pending = 0;
            if (data.isEmpty() || (quint64)data.size() > channel->size - channel->fetched) {
                channel->failed = true;
            }
            else {
                channel->fetched += data.size();
                channel->chunks.enqueue(data);
                index = channel->index;
                request = nextRequest(*channel, offset);
            }
            SetEvent(channel->changed);
        }
        if (request != 0) {
            m_Callback(request, index, offset);
        }
    }

    // Accepts reads again, because an application starts another paste
    void beginPaste()
    {
        QMutexLocker locker(&m_Lock);
        m_Canceled = false;
    }

    void cancel()
    {
        QMutexLocker locker(&m_Lock);
        m_Canceled = true;
        cancelChannels();
    }

    void stop()
    {
        QMutexLocker locker(&m_Lock);
        m_Stopped = true;
        cancelChannels();
    }

    const QVector<File> files;

private:
    // The lock must be held to call the following functions

    // Returns zero if no more data is needed for now
    quint32 nextRequest(Channel& channel, quint64& offset)
    {
        if (m_Stopped || channel.pending != 0 || channel.failed || channel.canceled ||
                channel.chunks.size() >= BUFFERED_CHUNKS || channel.fetched >= channel.size) {
            return 0;
        }
        if (++m_LastRequest == 0) {
            ++m_LastRequest;
        }
        for (const std::weak_ptr<Channel>& other : m_Channels) {
            if (other.lock().get() == &channel) {
                m_Requests.insert(m_LastRequest, other);
            }
        }
        channel.pending = m_LastRequest;
        offset = channel.fetched;
        return m_LastRequest;
    }

    void reset(Channel& channel, quint64 position)
    {
        m_Requests.remove(channel.pending);
        channel.pending = 0;
        channel.chunks.clear();
        channel.consumed = 0;
        channel.failed = false;
        channel.position = position;
        channel.fetched = position;
    }

    void cancelChannels()
    {
        m_Requests.clear();
        for (const std::weak_ptr<Channel>& other : m_Channels) {
            if (const std::shared_ptr<Channel> channel = other.lock()) {
                channel->pending = 0;
                channel->canceled = true;
                SetEvent(channel->changed);
            }
        }
    }

    // Never called with the lock held
    const RequestCallback m_Callback;

    QMutex m_Lock;
    std::vector<std::weak_ptr<Channel>> m_Channels;
    QMap<quint32, std::weak_ptr<Channel>> m_Requests;
    quint32 m_LastRequest = 0;
    bool m_Canceled = false;
    bool m_Stopped = false;
};

// Loads a file while it is being read
class VirtualFiles::Stream final : public IStream
{
public:
    Stream(const std::shared_ptr<Source>& source, const std::shared_ptr<Channel>& channel)
        : m_References(1), m_Source(source), m_Channel(channel) {}

    virtual ~Stream()
    {
        m_Source->close(*m_Channel);
    }

    STDMETHODIMP QueryInterface(REFIID id, void** object) override
    {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (id != __uuidof(IUnknown) && id != __uuidof(ISequentialStream) && id != __uuidof(IStream)) {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        *object = static_cast<IStream*>(this);
        AddRef();
        return S_OK;
    }

    STDMETHODIMP_(ULONG) AddRef() override
    {
        return ++m_References;
    }

    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG remaining = --m_References;
        if (remaining == 0) {
            delete this;
        }
        return remaining;
    }

    STDMETHODIMP Read(void* target, ULONG length, ULONG* read) override
    {
        // A nested call may release this object while we wait for data
        AddRef();
        size_t count = 0;
        const HRESULT status = m_Source->read(*m_Channel, static_cast<char*>(target), length, count);
        Release();
        if (read != nullptr) {
            *read = (ULONG)count;
        }
        return SUCCEEDED(status) && count < length ? S_FALSE : status;
    }

    STDMETHODIMP Seek(LARGE_INTEGER distance, DWORD origin, ULARGE_INTEGER* position) override
    {
        LONGLONG target = distance.QuadPart;
        if (origin == STREAM_SEEK_CUR) {
            target += m_Source->position(*m_Channel);
        }
        else if (origin == STREAM_SEEK_END) {
            target += m_Channel->size;
        }
        else if (origin != STREAM_SEEK_SET) {
            return STG_E_INVALIDFUNCTION;
        }
        if (target < 0) {
            return STG_E_INVALIDFUNCTION;
        }
        m_Source->seek(*m_Channel, target);
        if (position != nullptr) {
            position->QuadPart = target;
        }
        return S_OK;
    }

    STDMETHODIMP Stat(STATSTG* stat, DWORD) override
    {
        if (stat == nullptr) {
            return STG_E_INVALIDPOINTER;
        }
        *stat = {};
        stat->type = STGTY_STREAM;
        stat->cbSize.QuadPart = m_Channel->size;
        stat->grfMode = STGM_READ;
        return S_OK;
    }

    STDMETHODIMP CopyTo(IStream* target, ULARGE_INTEGER length, ULARGE_INTEGER* read, ULARGE_INTEGER* written) override
    {
        std::vector<char> buffer(256 * 1024);
        ULONGLONG total = 0;
        HRESULT status = target != nullptr ? S_OK : STG_E_INVALIDPOINTER;
        while (SUCCEEDED(status) && total < length.QuadPart) {
            ULONG count = 0;
            status = Read(buffer.data(), (ULONG)std::min<ULONGLONG>(buffer.size(), length.QuadPart - total), &count);
            if (FAILED(status) || count == 0) {
                break;
            }
            status = target->Write(buffer.data(), count, nullptr);
            if (SUCCEEDED(status)) {
                total += count;
            }
        }
        if (read != nullptr) {
            read->QuadPart = total;
        }
        if (written != nullptr) {
            written->QuadPart = total;
        }
        return SUCCEEDED(status) ? S_OK : status;
    }

    STDMETHODIMP Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }
    STDMETHODIMP SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
    STDMETHODIMP Commit(DWORD) override { return S_OK; }
    STDMETHODIMP Revert() override { return S_OK; }
    STDMETHODIMP LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    STDMETHODIMP UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    STDMETHODIMP Clone(IStream**) override { return E_NOTIMPL; }

private:
    std::atomic<ULONG> m_References;
    const std::shared_ptr<Source> m_Source;
    const std::shared_ptr<Channel> m_Channel;
};

static CLIPFORMAT clipboardFormat(const wchar_t* name)
{
    return (CLIPFORMAT)RegisterClipboardFormatW(name);
}

static HGLOBAL allocateGlobal(const void* data, size_t size)
{
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (memory != nullptr) {
        memcpy(GlobalLock(memory), data, size);
        GlobalUnlock(memory);
    }
    return memory;
}

// Describes the files to other applications
class VirtualFiles::DataObject final : public IDataObject, public IDataObjectAsyncCapability
{
public:
    explicit DataObject(const std::shared_ptr<Source>& source)
        : m_References(1),
          m_InOperation(false),
          m_Source(source),
          m_DescriptorFormat(clipboardFormat(CFSTR_FILEDESCRIPTORW)),
          m_ContentsFormat(clipboardFormat(CFSTR_FILECONTENTS)),
          m_DropEffectFormat(clipboardFormat(CFSTR_PREFERREDDROPEFFECT))
    {
        const auto addFormat = [this](CLIPFORMAT format, DWORD medium) {
            m_Formats.push_back({format, nullptr, DVASPECT_CONTENT, -1, medium});
        };
        addFormat(m_DescriptorFormat, TYMED_HGLOBAL);
        addFormat(m_ContentsFormat, TYMED_ISTREAM);
        addFormat(m_DropEffectFormat, TYMED_HGLOBAL);

        // Sunshine marks its content with the same format
        addFormat(clipboardFormat(L"MoonlightClipboardSync"), TYMED_HGLOBAL);

        // Keeps clipboard tools from starting a transfer
        addFormat(clipboardFormat(L"ExcludeClipboardContentFromMonitorProcessing"), TYMED_HGLOBAL);
    }

    virtual ~DataObject() = default;

    ULONG references() const
    {
        return m_References;
    }

    STDMETHODIMP QueryInterface(REFIID id, void** object) override
    {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (id == __uuidof(IUnknown) || id == __uuidof(IDataObject)) {
            *object = static_cast<IDataObject*>(this);
        }
        else if (id == __uuidof(IDataObjectAsyncCapability)) {
            *object = static_cast<IDataObjectAsyncCapability*>(this);
        }
        else {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    STDMETHODIMP_(ULONG) AddRef() override
    {
        return ++m_References;
    }

    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG remaining = --m_References;
        if (remaining == 0) {
            delete this;
        }
        return remaining;
    }

    STDMETHODIMP GetData(FORMATETC* format, STGMEDIUM* medium) override
    {
        if (medium == nullptr) {
            return E_POINTER;
        }
        *medium = {};
        const HRESULT status = QueryGetData(format);
        if (status != S_OK) {
            return status;
        }

        if (format->cfFormat == m_ContentsFormat) {
            // Some applications don't set the index if there is only one file
            const LONG index = format->lindex == -1 && m_Source->files.size() == 1 ? 0 : format->lindex;
            if (index < 0 || index >= m_Source->files.size() || m_Source->files[index].directory) {
                return DV_E_LINDEX;
            }
            const std::shared_ptr<Channel> channel = m_Source->open(index);
            if (!channel) {
                return HRESULT_FROM_WIN32(ERROR_CANCELLED);
            }
            medium->tymed = TYMED_ISTREAM;
            medium->pstm = new Stream(m_Source, channel);
            return S_OK;
        }

        if (format->cfFormat == m_DescriptorFormat) {
            m_Source->beginPaste();
            medium->hGlobal = describeFiles();
        }
        else if (format->cfFormat == m_DropEffectFormat) {
            const DWORD effect = DROPEFFECT_COPY;
            medium->hGlobal = allocateGlobal(&effect, sizeof(effect));
        }
        else {
            const char marker = 1;
            medium->hGlobal = allocateGlobal(&marker, sizeof(marker));
        }
        medium->tymed = TYMED_HGLOBAL;
        return medium->hGlobal != nullptr ? S_OK : E_OUTOFMEMORY;
    }

    STDMETHODIMP QueryGetData(FORMATETC* format) override
    {
        if (format == nullptr) {
            return E_POINTER;
        }
        for (const FORMATETC& supported : m_Formats) {
            if (supported.cfFormat == format->cfFormat) {
                return format->dwAspect != DVASPECT_CONTENT ? DV_E_DVASPECT :
                       (format->tymed & supported.tymed) ? S_OK : DV_E_TYMED;
            }
        }
        return DV_E_FORMATETC;
    }

    STDMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* result) override
    {
        if (result == nullptr) {
            return E_POINTER;
        }
        result->ptd = nullptr;
        return E_NOTIMPL;
    }

    STDMETHODIMP EnumFormatEtc(DWORD direction, IEnumFORMATETC** enumerator) override
    {
        return direction == DATADIR_GET ? SHCreateStdEnumFmtEtc((UINT)m_Formats.size(), m_Formats.data(), enumerator) : E_NOTIMPL;
    }

    STDMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return DV_E_FORMATETC; }
    STDMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    STDMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

    // These functions keep Explorer responsive while it pastes the files
    STDMETHODIMP SetAsyncMode(BOOL) override { return S_OK; }

    STDMETHODIMP GetAsyncMode(BOOL* async) override
    {
        if (async == nullptr) {
            return E_POINTER;
        }
        *async = TRUE;
        return S_OK;
    }

    STDMETHODIMP StartOperation(IBindCtx*) override
    {
        m_InOperation = true;
        return S_OK;
    }

    STDMETHODIMP InOperation(BOOL* active) override
    {
        if (active == nullptr) {
            return E_POINTER;
        }
        *active = m_InOperation;
        return S_OK;
    }

    STDMETHODIMP EndOperation(HRESULT, IBindCtx*, DWORD) override
    {
        m_InOperation = false;
        return S_OK;
    }

private:
    HGLOBAL describeFiles() const
    {
        const QVector<File>& files = m_Source->files;
        const HGLOBAL memory = GlobalAlloc(GHND, offsetof(FILEGROUPDESCRIPTORW, fgd) + files.size() * sizeof(FILEDESCRIPTORW));
        if (memory == nullptr) {
            return nullptr;
        }
        auto* group = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(memory));
        group->cItems = (UINT)files.size();
        for (int i = 0; i < files.size(); i++) {
            FILEDESCRIPTORW& descriptor = group->fgd[i];
            descriptor.dwFlags = FD_ATTRIBUTES | FD_FILESIZE | FD_PROGRESSUI | FD_UNICODE;
            descriptor.dwFileAttributes = files[i].directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            descriptor.nFileSizeHigh = (DWORD)(files[i].size >> 32);
            descriptor.nFileSizeLow = (DWORD)files[i].size;
            const std::wstring path = QString(files[i].path).replace('/', '\\').left(MaxPathLength).toStdWString();
            memcpy(descriptor.cFileName, path.c_str(), (path.size() + 1) * sizeof(wchar_t));
        }
        GlobalUnlock(memory);
        return memory;
    }

    std::atomic<ULONG> m_References;
    std::atomic<bool> m_InOperation;
    const std::shared_ptr<Source> m_Source;
    const CLIPFORMAT m_DescriptorFormat;
    const CLIPFORMAT m_ContentsFormat;
    const CLIPFORMAT m_DropEffectFormat;
    std::vector<FORMATETC> m_Formats;
};

class VirtualFiles::OfferThread : public QThread
{
public:
    explicit OfferThread(const std::shared_ptr<Source>& source) : m_Source(source), m_Window(nullptr), m_Stop(false)
    {
        setObjectName("Clipboard Files");
    }

    void startAndWait()
    {
        start();
        m_Ready.acquire();
    }

    void stop()
    {
        m_Stop = true;
        if (m_Window != nullptr) {
            PostMessageW(m_Window, WM_OFFER_STOP, 0, 0);
        }
        wait();
    }

private:
    void run() override
    {
        const HRESULT initialized = OleInitialize(nullptr);
        m_Window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        m_Ready.release();

        auto* object = new DataObject(m_Source);
        HRESULT status = SUCCEEDED(initialized) && m_Window != nullptr ? CLIPBRD_E_CANT_OPEN : E_FAIL;
        for (int attempt = 0; attempt < OFFER_ATTEMPTS && status == CLIPBRD_E_CANT_OPEN && !m_Stop; attempt++) {
            // Other applications may have the clipboard open for a moment
            if (attempt > 0) {
                Sleep(OFFER_RETRY_DELAY_MS);
            }
            status = OleSetClipboard(object);
        }
        if (SUCCEEDED(status)) {
            SetTimer(m_Window, 1, OFFER_CHECK_INTERVAL_MS, nullptr);
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Unable to offer copied files: %lx", status);
        }

        // The offer ends when other content replaces it on the clipboard and no application uses it anymore.
        // Messages are also handled while a read waits, so this can't depend on seeing a particular message.
        MSG message;
        while (SUCCEEDED(status) && !m_Stop && (object->references() > 1 || m_Source->isInUse()) &&
               GetMessageW(&message, nullptr, 0, 0) > 0) {
            DispatchMessageW(&message);
        }

        m_Source->stop();
        if (SUCCEEDED(status) && OleIsCurrentClipboard(object) == S_OK) {
            OleSetClipboard(nullptr);
        }
        CoDisconnectObject(static_cast<IDataObject*>(object), 0);
        object->Release();
        if (m_Window != nullptr) {
            DestroyWindow(m_Window);
        }
        if (SUCCEEDED(initialized)) {
            OleUninitialize();
        }
    }

    const std::shared_ptr<Source> m_Source;
    QSemaphore m_Ready;
    HWND m_Window;
    std::atomic<bool> m_Stop;
};

VirtualFiles::VirtualFiles(const QVector<File>& files, const RequestCallback& requestCallback)
    : m_Source(std::make_shared<Source>(files, requestCallback)),
      m_Thread(new OfferThread(m_Source))
{
    m_Thread->startAndWait();
}

VirtualFiles::~VirtualFiles()
{
    m_Source->stop();
    m_Thread->stop();
}

void VirtualFiles::supply(quint32 request, const QByteArray& data)
{
    m_Source->supply(request, data);
}

void VirtualFiles::cancel()
{
    m_Source->cancel();
}

bool VirtualFiles::isFinished() const
{
    return m_Thread->isFinished();
}
