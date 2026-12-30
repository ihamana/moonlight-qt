#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

#include <functional>
#include <memory>

// Files on the Windows clipboard whose content is only requested when they are pasted.
//
// The files are offered by a separate thread, because Windows calls it whenever an
// application uses the clipboard. All functions can be called from any thread.
class VirtualFiles
{
public:
    struct File
    {
        QString path;       // Relative path separated by forward slashes
        quint64 size = 0;
        bool directory = false;
    };

    // Receives a request ID, the index of a file, and the offset of the wanted data
    using RequestCallback = std::function<void(quint32 request, int index, quint64 offset)>;

    // Longest path that Windows accepts
    static constexpr int MaxPathLength = 259;

    // Replaces the content of the clipboard
    VirtualFiles(const QVector<File>& files, const RequestCallback& requestCallback);

    // Removes the files from the clipboard if they are still there, and fails a paste in progress
    ~VirtualFiles();

    // Answers a request with any number of bytes, or an empty array if they can't be read
    void supply(quint32 request, const QByteArray& data);

    // Fails a paste in progress. The files can be pasted again.
    void cancel();

    // Returns true if no application can use the files anymore
    bool isFinished() const;

private:
    class Source;
    class Channel;
    class Stream;
    class DataObject;
    class OfferThread;

    std::shared_ptr<Source> m_Source;
    std::unique_ptr<OfferThread> m_Thread;
};
