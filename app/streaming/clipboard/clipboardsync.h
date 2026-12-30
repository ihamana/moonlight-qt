#pragma once

#include "backend/nvcomputer.h"
#include "settings/streamingpreferences.h"
#include "SDL_compat.h"

#include <QDateTime>
#include <QMutex>
#include <QSharedPointer>
#include <QStringList>
#include <QThread>
#include <QVector>
#include <QWaitCondition>

#include <atomic>
#include <memory>

// Pushed when ClipboardSync::handleEvent() must run on the main thread
#define SDL_CODE_CLIPBOARD_SYNC 107

// Synchronizes the local clipboard with the host while streaming.
//
// The clipboard itself is only accessed on the main thread. Network and file
// operations run on worker threads: one waits for the host's clipboard and
// downloads from it, another one uploads. Whatever was copied last wins, so
// a new copy on either side cancels any transfer that is still in progress.
//
// If the host supports it, copied files are only announced to the other side.
// Two more threads transfer their content when they are pasted there. A new copy
// doesn't affect a paste that is already in progress.
class ClipboardSync
{
public:
    struct Entry
    {
        QString path;       // Relative path separated by forward slashes
        quint64 size = 0;
        bool directory = false;
        QString source;     // Local path (uploads only)
        QByteArray data;    // Content if there is no local path (uploads only)
        QDateTime modified; // Time of the last change when the file was copied (uploads only)
    };

    // Returns nullptr if the host or the user's preferences don't allow synchronization
    static std::unique_ptr<ClipboardSync> create(const QSharedPointer<NvComputer>& computer,
                                                 const StreamingPreferences& preferences,
                                                 SDL_Window* window);

    ~ClipboardSync();

    // These functions must be called on the main thread
    void notifyFocusGained();
    void notifyFocusLost();
    void notifyClipboardUpdate();
    void checkLocalClipboard();
    void cancelTransfer();

    // Applies results from the worker threads. Returns true if statusText() has changed.
    bool handleEvent();

    // Expires old status messages. Returns true if statusText() has changed.
    bool handleTick();

    // Message to show to the user, or an empty string
    const QByteArray& statusText() const
    {
        return m_StatusText;
    }

    // Returns true if a path received from the host can't escape its transfer directory
    static bool isSafeRelativePath(const QString& path);

private:
    enum class ContentType
    {
        None,
        Text,
        Files,
        HostFiles,
        Image,
        TooLarge
    };

    struct Content
    {
        ContentType type = ContentType::None;
        QString text;
        QStringList files;
        QVector<Entry> hostFiles;   // Files that are downloaded when they are pasted
        quint64 hostSequence = 0;   // Identifies them on the host
        QByteArray png;     // At least one of these is set for images
        QByteArray dib;     // Content of CF_DIB
    };

    class RateLimiter;
    class CompressionPolicy;
    class Transfer;
    class ReceiveThread;
    class SendThread;
    class PasteThread;
    class ServeThread;

    ClipboardSync(const QSharedPointer<NvComputer>& computer, bool syncText, bool syncImages, bool syncFiles,
                  bool compressFiles, bool deferFiles, SDL_Window* window);

    // Main thread only
    quint64 clipboardId() const;
    Content readClipboard(bool allowSynchronized) const;
    bool writeClipboard(const Content& content);

    // Any thread
    void postContent(const Content& content, quint64 generation);
    void postStatus(const QByteArray& text, int durationMs);
    void pushEvent();
    static QString stagingRoot();
    static bool canDefer(const QVector<Entry>& entries);

    const QSharedPointer<NvComputer> m_Computer;
    const bool m_SyncText;
    const bool m_SyncImages;
    const bool m_SyncFiles;
    const bool m_CompressFiles;
    const bool m_DeferFiles;
    SDL_Window* const m_Window;

    bool m_Focused;
    quint64 m_InitialClipboardId;
    quint64 m_LastClipboardId;
    quint64 m_ClipboardUpdates;
    QString m_LastReceivedText;
    QByteArray m_StatusText;
    Uint32 m_StatusExpiry;

    // Incremented whenever something is copied locally or the user cancels
    std::atomic<quint64> m_LocalGeneration;

    QMutex m_PendingLock;
    bool m_HasPendingContent;
    Content m_PendingContent;
    quint64 m_PendingGeneration;
    bool m_HasPendingStatus;
    QByteArray m_PendingStatus;
    int m_PendingStatusDurationMs;

    std::unique_ptr<SendThread> m_SendThread;
    std::unique_ptr<ReceiveThread> m_ReceiveThread;

    // Only used if files are transferred when they are pasted
    std::unique_ptr<PasteThread> m_PasteThread;
    std::unique_ptr<ServeThread> m_ServeThread;
};
