#pragma once

#include <KParts/ReadOnlyPart>
#include <KPluginFactory>
#include <QHash>
#include <QList>
#include <QMetaObject>
#include <QPointer>
#include <QSet>
#include <QUrl>

class QEvent;
class QLabel;
class QProcess;
class QQuickWidget;
class QTcpSocket;
class QTimer;
class QWebSocket;
class QWebEngineView;

namespace KTextEditor
{
class Document;
class MovingRange;
class View;
}

/**
 * KParts read-only part that shows a live Typst preview inside Kate's
 * Document Preview pane.
 *
 * It starts (or reuses) `tinymist preview --no-open <file>` on the default
 * tinymist preview address http://127.0.0.1:23625/ and embeds that page in a
 * QWebEngineView. Unsaved Kate buffers are synced to tinymist as memory files
 * through the control-plane WebSocket, and scroll position is kept in sync
 * with the editor.
 */
class TypstPreviewPart : public KParts::ReadOnlyPart
{
    Q_OBJECT

public:
    TypstPreviewPart(QWidget *parentWidget, QObject *parent, const KPluginMetaData &data, const QVariantList &args);
    ~TypstPreviewPart() override;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

public Q_SLOTS:
    bool openUrl(const QUrl &url) override;
    bool closeUrl() override;

private:
    void ensureQuickWidgetHook();
    void hideSnapshotOverlay();
    void handleViewShown();
    void scheduleViewShownRefresh();
    void probeServer(int generation, int attempt);
    void stopOwnedProcess();
    void startServer(const QString &file);
    void writePidFile(qint64 pid);
    void removePidFileIfOwned(qint64 pid);

    // Scroll sync with the editor (tinymist preview control-plane WebSocket).
    void ensureWebSocket();
    void handleControlMessage(const QString &message);
    void setupEditorSync();
    void detachEditorSync();
    void attachView(KTextEditor::View *view);
    void schedulePanelSync(int line, int column);
    void sendPanelScroll(int line, int column);
    void sendCurrentCursor();
    void editorScrollTo(const QString &filepath, int line, int column);
    void highlightSyncPosition(KTextEditor::View *view, int line);
    void clearSyncHighlight();

    // Unsaved-buffer sync (tinymist memory files).
    void setupMemorySync();
    void attachMemoryDocument(KTextEditor::Document *doc);
    QList<KTextEditor::Document *> openDocuments() const;
    QString memoryPathForDocument(KTextEditor::Document *doc) const;
    void scheduleMemoryUpdate(const QString &path, KTextEditor::Document *doc);
    void removeMemoryFile(const QString &path);
    void sendRemoveMemoryFiles(const QStringList &paths);
    void resetMemorySyncState();

    static QString runBasePath();
    static QString pidFilePath();
    static QString logFilePath();
    static QString previewUrl();
    static QString commandLineOf(qint64 pid);
    static bool isTinymistPreview(qint64 pid);
    static QString resolveRealFile(const QString &file);

    QWebEngineView *m_view = nullptr;
    QLabel *m_snapshot = nullptr; // last visible preview frame, shown while reopening
    QPointer<QQuickWidget> m_quickWidget;
    bool m_newFrameReady = false;
    bool m_pageReady = false; // the preview page has finished loading successfully
    bool m_viewCollapsed = false; // the preview pane was hidden/collapsed to zero size
    bool m_viewShownPending = false;
    QProcess *m_process = nullptr;
    qint64 m_ownedPid = 0; // pid of the server started by this part (0 if none)
    QString m_currentFile; // file passed to openUrl (may be Kate's preview temp copy)
    QString m_serverFile;  // file the preview server compiles (the real document when known)
    int m_generation = 0;  // bumped on every openUrl to invalidate stale probes

    QWebSocket *m_ws = nullptr;
    QTimer *m_syncTimer = nullptr;     // debounces editor -> preview scroll requests
    QTimer *m_wsRetryTimer = nullptr;  // reconnects the control-plane socket
    QTimer *m_framePollTimer = nullptr; // waits for a new preview frame after reopening
    QTimer *m_overlayFallbackTimer = nullptr;
    int m_pendingLine = -1;
    int m_pendingColumn = -1;
    QPointer<KTextEditor::Document> m_editorDoc;
    QList<QMetaObject::Connection> m_editorConnections;
    bool m_suppressPanelSync = false;

    // Temporary highlight shown at a position synced from a preview click.
    KTextEditor::MovingRange *m_syncHighlight = nullptr;
    QPointer<KTextEditor::Document> m_syncHighlightDoc;
    int m_syncHighlightGeneration = 0;

    // Unsaved-buffer sync: paths currently shadowed in tinymist's VFS.
    bool m_memoryFilesSynced = false; // syncEditorChanges was handled on the current connection
    bool m_memoryAppConnected = false;
    QSet<QString> m_shadowPaths;
    QSet<KTextEditor::Document *> m_memoryAttachedDocs;
};
