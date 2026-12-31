#include "typstpreviewpart.h"

#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QApplication>
#include <QColor>
#include <QHostAddress>
#include <QHash>
#include <QLabel>
#include <QPixmap>
#include <QQuickWidget>
#include <QResizeEvent>
#include <QSet>
#include <QStringList>
#include <QTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QWebEnginePage>
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWebEngineView>
#include <QWebSocket>

#include <KTextEditor/Application>
#include <KTextEditor/Attribute>
#include <KTextEditor/Document>
#include <KTextEditor/Editor>
#include <KTextEditor/MainWindow>
#include <KTextEditor/MovingRange>
#include <KTextEditor/Range>
#include <KTextEditor/View>

#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <unistd.h>

namespace {
constexpr quint16 kPreviewPort = 23625;
constexpr quint16 kControlPort = 23626;
constexpr int kProbeAttempts = 100; // 100 x 100ms = 10s

// tinymist maps the editor cursor to the rendered page by looking at the
// Typst syntax leaf before/after the cursor and only accepts text leaves.
// Cursors on markup (e.g. the "=" of a heading, a blank line, a rule) would
// resolve to nothing. Move the reported column onto a nearby letter/digit on
// the same line so the containing line still maps to its rendered position.
int refineSyncColumn(const QString &lineText, int column)
{
    const int len = lineText.size();
    column = qBound(0, column, len);
    auto textLike = [](QChar c) {
        return c.isLetterOrNumber();
    };
    if (column > 0 && textLike(lineText.at(column - 1))) {
        return column; // cursor right after text
    }
    if (column < len && textLike(lineText.at(column))) {
        return column; // cursor right before text
    }
    for (int d = 1; d < len; ++d) {
        const int forward = column + d;
        if (forward < len && textLike(lineText.at(forward))) {
            return forward + 1;
        }
        const int backward = column - d;
        if (backward >= 0 && textLike(lineText.at(backward))) {
            return backward + 1;
        }
    }
    return -1; // the line has no text at all (blank, rule, ...)
}

void dbg(const char *fmt, ...)
{
    if (!qEnvironmentVariableIsSet("KATE_TYPST_PREVIEW_DEBUG")) {
        return;
    }
    std::fprintf(stderr, "[%s] ", QTime::currentTime().toString(QStringLiteral("hh:mm:ss.zzz")).toUtf8().constData());
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

// The tinymist preview re-renders its SVG right after resolving a
// panelScrollTo jump (and its scroll handler triggers another re-render a
// moment later); replacing the SVG content resets the scroll container to the
// top and kills the smooth scroll we just started. Hold the requested scroll
// position until the next jump, or until the user actually scrolls/clicks in
// the preview.
QWebEngineScript makeScrollGuardScript()
{
    QWebEngineScript scrollGuard;
    scrollGuard.setName(QStringLiteral("typst-preview-scroll-guard"));
    scrollGuard.setInjectionPoint(QWebEngineScript::DocumentCreation);
    scrollGuard.setWorldId(QWebEngineScript::MainWorld);
    scrollGuard.setRunsOnSubFrames(false);
    scrollGuard.setSourceCode(QStringLiteral(R"JS(
(function () {
  if (window.__typstPreviewScrollGuard) { return; }
  window.__typstPreviewScrollGuard = true;
  var guard = null;
  var timer = null;
  var restore = function () {
    if (!guard) { return; }
    var el = guard.el;
    if (!el || !el.isConnected) {
      el = document.getElementById('typst-container-main');
      if (!el) { return; }
      guard.el = el;
    }
    if (Math.abs(el.scrollTop - guard.top) > 1) {
      el.scrollTop = guard.top;
    }
  };
  var tick = function () {
    if (!guard) { clearInterval(timer); timer = null; return; }
    restore();
  };
  var origScrollTo = Element.prototype.scrollTo;
  Element.prototype.scrollTo = function () {
    var arg = arguments[0];
    var result = origScrollTo.apply(this, arguments);
    if (arg && typeof arg === 'object' && typeof arg.top === 'number') {
      guard = { el: this, top: arg.top };
      restore();
      if (!timer) { timer = setInterval(tick, 30); }
    }
    return result;
  };
  var cancel = function () { guard = null; };
  ['wheel', 'touchstart', 'mousedown', 'keydown'].forEach(function (ev) {
    window.addEventListener(ev, cancel, { passive: true, capture: true });
  });
  // While a jump scroll is being held, keep the preview's scroll-driven
  // re-render from firing: it would just reset the position again and start
  // an endless reset/restore loop (the preview visibly flashing between two
  // locations).
  window.addEventListener('scroll', function (event) {
    if (!guard || !event.target || event.target.id !== 'typst-container-main') { return; }
    restore();
    event.stopImmediatePropagation();
  }, { capture: true, passive: true });
  // This script runs at document creation, when document.documentElement does
  // not exist yet; wait until the document is parsed before observing it.
  var observeDoc = function () {
    if (!document.documentElement) { return; }
    try {
      new MutationObserver(restore).observe(document.documentElement, { childList: true, subtree: true });
    } catch (e) {}
  };
  if (document.documentElement) {
    observeDoc();
  } else {
    document.addEventListener('DOMContentLoaded', observeDoc, { once: true });
  }
})();
)JS"));
    return scrollGuard;
}

// Tinymist's preview replaces its whole SVG on every compile. Let Chromium
// skip layout/paint for off-screen pages so an edit only repaints the visible
// pages instead of the entire document.
QWebEngineScript makePreviewStyleScript()
{
    QWebEngineScript style;
    style.setName(QStringLiteral("typst-preview-page-style"));
    style.setInjectionPoint(QWebEngineScript::DocumentReady);
    style.setWorldId(QWebEngineScript::MainWorld);
    style.setRunsOnSubFrames(false);
    style.setSourceCode(QStringLiteral(R"JS(
(function () {
  if (document.getElementById('typst-preview-page-style')) { return; }
  var style = document.createElement('style');
  style.id = 'typst-preview-page-style';
  style.textContent = '.typst-page { content-visibility: auto; }';
  (document.head || document.documentElement).appendChild(style);
})();
)JS"));
    return style;
}
}

class PreviewWebView : public QWebEngineView
{
public:
    using QWebEngineView::QWebEngineView;

protected:
    void hideEvent(QHideEvent *event) override
    {
        QWebEngineView::hideEvent(event);
        // Kate hides the whole preview pane when its toolview is closed.
        // Keep the page itself visible so Chromium does not suspend rendering
        // and can deliver a fresh frame sooner when the pane is reopened.
        if (QWebEnginePage *p = page()) {
            p->setVisible(true);
        }
    }
};

TypstPreviewPart::TypstPreviewPart(QWidget *parentWidget, QObject *parent, const KPluginMetaData &data, const QVariantList &args)
    : KParts::ReadOnlyPart(parent, data)
{
    Q_UNUSED(args);

    m_view = new PreviewWebView(parentWidget);
    m_view->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    m_view->installEventFilter(this);

    // Chromium shows its grey page background for a moment while it resumes
    // painting after the pane is reopened. Keep the last painted frame in a
    // lightweight overlay until a fresh frame has actually been rendered.
    m_snapshot = new QLabel(m_view);
    m_snapshot->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_snapshot->setScaledContents(true);
    m_snapshot->hide();

    m_framePollTimer = new QTimer(this);
    m_framePollTimer->setInterval(10);
    connect(m_framePollTimer, &QTimer::timeout, this, [this]() {
        if (!m_view || !m_view->page() || !m_snapshot || !m_snapshot->isVisible()) {
            m_framePollTimer->stop();
            return;
        }
        m_view->page()->runJavaScript(QStringLiteral("window.__typstFrame === 1 ? 1 : 0"), [this](const QVariant &result) {
            if (!m_framePollTimer || !m_framePollTimer->isActive() || result.toInt() != 1) {
                return;
            }
            m_framePollTimer->stop();
            ensureQuickWidgetHook();
            if (m_quickWidget) {
                m_newFrameReady = true;
                m_quickWidget->update();
            } else {
                hideSnapshotOverlay();
            }
        });
    });

    m_overlayFallbackTimer = new QTimer(this);
    m_overlayFallbackTimer->setSingleShot(true);
    connect(m_overlayFallbackTimer, &QTimer::timeout, this, [this]() {
        hideSnapshotOverlay();
    });

    setWidget(m_view);

    // Debounced editor -> preview scroll sync.
    m_syncTimer = new QTimer(this);
    m_syncTimer->setSingleShot(true);
    m_syncTimer->setInterval(100);
    connect(m_syncTimer, &QTimer::timeout, this, [this]() {
        sendPanelScroll(m_pendingLine, m_pendingColumn);
    });

    // Keep trying to (re)connect the control-plane socket, e.g. after the
    // preview server was restarted for another file.
    m_wsRetryTimer = new QTimer(this);
    m_wsRetryTimer->setInterval(1000);
    connect(m_wsRetryTimer, &QTimer::timeout, this, [this]() {
        if (!m_currentFile.isEmpty()) {
            ensureWebSocket();
        }
    });
    m_wsRetryTimer->start();

    // Once a page/reload has finished rendering, bring the preview to the
    // editor's cursor position.
    connect(m_view, &QWebEngineView::loadFinished, this, [this](bool ok) {
        m_pageReady = ok;
        if (ok) {
            QTimer::singleShot(400, this, [this]() {
                sendCurrentCursor();
            });
        }
    });
}

TypstPreviewPart::~TypstPreviewPart()
{
    ++m_generation;
    detachEditorSync();
    stopOwnedProcess();
}

void TypstPreviewPart::ensureQuickWidgetHook()
{
    if (!m_view) {
        return;
    }
    QQuickWidget *qw = m_view->findChild<QQuickWidget *>();
    if (qw && qw != m_quickWidget) {
        m_quickWidget = qw;
        qw->installEventFilter(this);
    }
}

void TypstPreviewPart::hideSnapshotOverlay()
{
    if (m_framePollTimer) {
        m_framePollTimer->stop();
    }
    if (m_overlayFallbackTimer) {
        m_overlayFallbackTimer->stop();
    }
    if (m_view && m_view->page() && m_pageReady && !m_currentFile.isEmpty()) {
        m_view->page()->runJavaScript(QStringLiteral("window.__typstStop = true;"));
    }
    if (m_snapshot) {
        m_snapshot->hide();
    }
    m_newFrameReady = false;
}

bool TypstPreviewPart::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_quickWidget && event->type() == QEvent::Paint) {
        if (m_newFrameReady && m_snapshot && m_snapshot->isVisible()) {
            m_newFrameReady = false;
            QTimer::singleShot(0, this, [this]() {
                hideSnapshotOverlay();
            });
        }
    }
    if (watched == m_view) {
        if (event->type() == QEvent::Show) {
            ensureQuickWidgetHook();
            scheduleViewShownRefresh();
        } else if (event->type() == QEvent::Resize) {
            ensureQuickWidgetHook();
            const auto *re = static_cast<QResizeEvent *>(event);
            if (re->size().width() <= 1 || re->size().height() <= 1) {
                m_viewCollapsed = true;
            } else {
                if (m_snapshot) {
                    m_snapshot->setGeometry(m_view->rect());
                }
                if (m_viewCollapsed) {
                    m_viewCollapsed = false;
                    scheduleViewShownRefresh();
                }
            }
        } else if (event->type() == QEvent::Hide) {
            ensureQuickWidgetHook();
            m_viewCollapsed = true;
            hideSnapshotOverlay();
            if (m_snapshot && m_pageReady && !m_currentFile.isEmpty()
                && m_view->url() == QUrl(previewUrl())) {
                QPixmap shot = m_view->grab();
                if (!shot.isNull()) {
                    m_snapshot->setPixmap(shot);
                    m_snapshot->setGeometry(m_view->rect());
                    m_snapshot->show();
                    m_snapshot->raise();
                }
            }
        }
    }
    return KParts::ReadOnlyPart::eventFilter(watched, event);
}

void TypstPreviewPart::scheduleViewShownRefresh()
{
    if (m_viewShownPending) {
        return;
    }
    m_viewShownPending = true;
    QTimer::singleShot(0, this, [this]() {
        m_viewShownPending = false;
        handleViewShown();
    });
}

void TypstPreviewPart::handleViewShown()
{
    ensureQuickWidgetHook();
    if (!m_view || !m_view->isVisible() || !m_pageReady || m_currentFile.isEmpty()) {
        hideSnapshotOverlay();
        return;
    }
    if (m_view->url() != QUrl(previewUrl())) {
        hideSnapshotOverlay();
        return;
    }
    // Kate collapses the Document Preview toolview by hiding/resizing its
    // container. That can leave QtWebEngine's page marked as hidden, in which
    // case Chromium stops painting (the pane shows only the page background).
    // Restore the page state explicitly and trigger a repaint.
    // Keep the preview's current scroll offset; do not resync it to the editor
    // cursor here. Only reload if the rendered document disappeared.
    QWebEnginePage *page = m_view->page();
    if (!page->isVisible()) {
        page->setVisible(true);
    }
    if (page->lifecycleState() != QWebEnginePage::LifecycleState::Active) {
        page->setLifecycleState(QWebEnginePage::LifecycleState::Active);
    }
    m_view->update();
    if (m_snapshot && m_snapshot->isVisible()) {
        m_newFrameReady = false;
        // Wait until the preview layout has settled across two animation
        // frames; Chromium briefly lays out the pages differently right after
        // the view becomes visible, which would otherwise show a vertical jump.
        page->runJavaScript(QStringLiteral(
            "window.__typstFrame = 0; window.__typstStable = 0; window.__typstLastH = -1; window.__typstStop = false; "
            "(function check() { requestAnimationFrame(function () { "
            "if (window.__typstStop) { return; } "
            "var m = document.getElementById('typst-container-main'); "
            "var h = m ? m.scrollHeight : -1; "
            "if (h > 0 && h === window.__typstLastH) { window.__typstStable++; } "
            "else { window.__typstLastH = h; window.__typstStable = 0; } "
            "if (window.__typstStable >= 2) { window.__typstFrame = 1; } "
            "requestAnimationFrame(check); }); })();"));
        m_framePollTimer->start();
        m_overlayFallbackTimer->start(1000);
    }
    page->runJavaScript(QStringLiteral("(function () { var a = document.getElementById('typst-app'); return (a && a.firstElementChild) ? 'ok' : 'empty'; })()"),
                        [this](const QVariant &result) {
                            if (result.toString() == QLatin1String("empty")) {
                                // The page lost its rendered document while hidden;
                                // reload it and let loadFinished resync the cursor.
                                hideSnapshotOverlay();
                                m_pageReady = false;
                                m_view->load(QUrl(previewUrl()));
                            }
                        });
}

bool TypstPreviewPart::openUrl(const QUrl &url)
{
    if (!url.isLocalFile()) {
        m_view->setHtml(QStringLiteral("<h3>Typst preview</h3><p>Only local files can be previewed.</p>"));
        return false;
    }

    const QString file = QFileInfo(url.toLocalFile()).absoluteFilePath();
    // Kate's Document Preview plugin always hands us a temporary copy of the
    // buffer (/tmp/kate-preview-XXXXXX.typ). Compiling that copy would break
    // relative paths (e.g. image("fig/plot.svg")), so map it back to the real
    // open document when possible.
    const QString serverFile = resolveRealFile(file);
    m_currentFile = file;
    setUrl(url);
    ++m_generation;

    // Reuse a preview server that already serves exactly this file (it may
    // have been started by us, by the External Tool wrapper or by hand).
    bool reuse = false;
    {
        QFile pf(pidFilePath());
        if (pf.open(QIODevice::ReadOnly)) {
            const qint64 pid = pf.readAll().trimmed().toLongLong();
            if (pid > 0 && isTinymistPreview(pid) && commandLineOf(pid).contains(serverFile)) {
                reuse = true;
            }
        }
    }

    // Already displaying this file: tinymist preview watches the file and
    // pushes updates itself, so don't reload the page.
    if (reuse && serverFile == m_serverFile && m_view->url() == QUrl(previewUrl())) {
        return true;
    }

    if (!reuse) {
        startServer(serverFile);
    }
    m_serverFile = serverFile;
    resetMemorySyncState();
    setupEditorSync();
    setupMemorySync();
    ensureWebSocket();
    if (m_view->page()->scripts().find(QStringLiteral("typst-preview-scroll-guard")).isEmpty()) {
        m_view->page()->scripts().insert(makeScrollGuardScript());
    }
    if (m_view->page()->scripts().find(QStringLiteral("typst-preview-page-style")).isEmpty()) {
        m_view->page()->scripts().insert(makePreviewStyleScript());
    }
    probeServer(m_generation, 0);
    return true;
}

bool TypstPreviewPart::closeUrl()
{
    // Invalidate pending connection probes; keep the server process (it is
    // stopped when this part is destroyed or reused for another file).
    ++m_generation;
    return true;
}

void TypstPreviewPart::probeServer(int generation, int attempt)
{
    if (generation != m_generation) {
        return;
    }

    auto *sock = new QTcpSocket(this);
    connect(sock, &QTcpSocket::connected, this, [this, sock, generation]() {
        sock->deleteLater();
        if (generation != m_generation) {
            return;
        }
        ensureWebSocket();
        hideSnapshotOverlay();
        m_pageReady = false;
        m_view->load(QUrl(previewUrl()));
    });
    connect(sock, &QTcpSocket::errorOccurred, this, [this, sock, generation, attempt](QAbstractSocket::SocketError) {
        sock->deleteLater();
        if (generation != m_generation) {
            return;
        }
        if (attempt < kProbeAttempts) {
            QTimer::singleShot(100, this, [this, generation, attempt]() {
                probeServer(generation, attempt + 1);
            });
            return;
        }
        m_view->setHtml(QStringLiteral("<h3>Typst preview server did not start</h3>"
                                       "<p>Could not connect to %1.</p><p>See the log at <code>%2</code>.</p>")
                            .arg(previewUrl(), logFilePath().toHtmlEscaped()));
    });
    sock->connectToHost(QHostAddress::LocalHost, kPreviewPort);
}

void TypstPreviewPart::startServer(const QString &file)
{
    // Stop a preview server started outside this part (External Tool
    // wrapper, previous browser preview, ...). Only one tinymist preview can
    // listen on the fixed preview port at a time.
    {
        QFile pf(pidFilePath());
        if (pf.open(QIODevice::ReadOnly)) {
            const qint64 oldPid = pf.readAll().trimmed().toLongLong();
            pf.close();
            if (oldPid > 0 && oldPid != m_ownedPid && isTinymistPreview(oldPid)) {
                ::kill(static_cast<pid_t>(oldPid), SIGTERM);
                QElapsedTimer timer;
                timer.start();
                while (timer.elapsed() < 2000 && ::kill(static_cast<pid_t>(oldPid), 0) == 0) {
                    QThread::msleep(20);
                }
                if (::kill(static_cast<pid_t>(oldPid), 0) == 0) {
                    ::kill(static_cast<pid_t>(oldPid), SIGKILL);
                }
            }
        }
    }

    stopOwnedProcess();
    QFile::remove(pidFilePath());

    QString program = QStandardPaths::findExecutable(QStringLiteral("tinymist"));
    if (program.isEmpty()) {
        const QString fallback = QDir::homePath() + QStringLiteral("/.local/bin/tinymist");
        if (QFileInfo::exists(fallback)) {
            program = fallback;
        }
    }
    if (program.isEmpty()) {
        m_view->setHtml(QStringLiteral("<h3>Typst preview</h3><p>Could not find the <code>tinymist</code> executable in PATH.</p>"));
        return;
    }

    auto *proc = new QProcess(this);
    proc->setProgram(program);
    proc->setArguments({QStringLiteral("preview"), QStringLiteral("--no-open"), file});
    proc->setWorkingDirectory(QFileInfo(file).absolutePath());
    proc->setProcessChannelMode(QProcess::MergedChannels);
    proc->setStandardInputFile(QProcess::nullDevice());
    proc->setStandardOutputFile(logFilePath(), QIODevice::WriteOnly | QIODevice::Truncate);
    proc->start();
    if (!proc->waitForStarted(3000)) {
        delete proc;
        m_view->setHtml(QStringLiteral("<h3>Typst preview server did not start</h3><p>Failed to launch <code>%1</code>.</p>")
                            .arg(program.toHtmlEscaped()));
        return;
    }

    m_process = proc;
    m_ownedPid = proc->processId();
    writePidFile(m_ownedPid);
}

void TypstPreviewPart::stopOwnedProcess()
{
    if (m_process) {
        m_process->disconnect(this);
        if (m_process->state() != QProcess::NotRunning) {
            m_process->terminate();
            if (!m_process->waitForFinished(1500)) {
                m_process->kill();
                m_process->waitForFinished(500);
            }
        }
        delete m_process;
        m_process = nullptr;
    }
    if (m_ownedPid > 0) {
        removePidFileIfOwned(m_ownedPid);
        m_ownedPid = 0;
    }
}

void TypstPreviewPart::writePidFile(qint64 pid)
{
    QFile pf(pidFilePath());
    if (pf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        pf.write(QByteArray::number(pid) + '\n');
    }
}

void TypstPreviewPart::removePidFileIfOwned(qint64 pid)
{
    QFile pf(pidFilePath());
    if (pf.open(QIODevice::ReadOnly)) {
        const qint64 content = pf.readAll().trimmed().toLongLong();
        pf.close();
        if (content == pid) {
            QFile::remove(pidFilePath());
        }
    }
}

QString TypstPreviewPart::runBasePath()
{
    QString tmp = qEnvironmentVariable("TMPDIR");
    if (tmp.isEmpty()) {
        tmp = QStringLiteral("/tmp");
    }
    while (tmp.endsWith(QLatin1Char('/')) && tmp.size() > 1) {
        tmp.chop(1);
    }
    return tmp + QStringLiteral("/kate-typst-preview-") + QString::number(::getuid());
}

QString TypstPreviewPart::pidFilePath()
{
    return runBasePath() + QStringLiteral(".pid");
}

QString TypstPreviewPart::logFilePath()
{
    return runBasePath() + QStringLiteral(".log");
}

QString TypstPreviewPart::previewUrl()
{
    return QStringLiteral("http://127.0.0.1:%1/").arg(kPreviewPort);
}

QString TypstPreviewPart::commandLineOf(qint64 pid)
{
    QFile f(QStringLiteral("/proc/%1/cmdline").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    QByteArray data = f.readAll();
    data.replace('\0', ' ');
    return QString::fromLocal8Bit(data).trimmed();
}

bool TypstPreviewPart::isTinymistPreview(qint64 pid)
{
    const QString cmd = commandLineOf(pid);
    return cmd.contains(QLatin1String("tinymist")) && (cmd.contains(QLatin1String(" preview ")) || cmd.endsWith(QLatin1String(" preview")));
}

QString TypstPreviewPart::resolveRealFile(const QString &file)
{
    const QFileInfo fi(file);
    if (!fi.fileName().startsWith(QLatin1String("kate-preview-"))
        || QDir::cleanPath(fi.absolutePath()) != QDir::cleanPath(QDir::tempPath())) {
        return file; // Not a Document Preview temp copy.
    }

    QFile tf(file);
    if (!tf.open(QIODevice::ReadOnly)) {
        return file;
    }
    const QString content = QString::fromUtf8(tf.readAll());
    tf.close();

    auto *editor = KTextEditor::Editor::instance();
    auto *app = editor ? editor->application() : nullptr;
    if (!app) {
        return file;
    }

    QString fallback;
    const auto docs = app->documents();
    for (KTextEditor::Document *doc : docs) {
        const QUrl docUrl = doc->url();
        if (!docUrl.isLocalFile() || docUrl.toLocalFile().isEmpty()) {
            continue;
        }
        const QString text = doc->text();
        if (text == content) {
            return docUrl.toLocalFile();
        }
        if (fallback.isEmpty() && text.trimmed() == content.trimmed()) {
            fallback = docUrl.toLocalFile();
        }
    }
    // If no open document matches, compile the temp copy (fine for
    // self-contained documents; relative assets may not resolve).
    return fallback.isEmpty() ? file : fallback;
}

void TypstPreviewPart::ensureWebSocket()
{
    if (m_currentFile.isEmpty()) {
        return;
    }
    if (!m_ws) {
        m_ws = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
        connect(m_ws, &QWebSocket::connected, this, [this]() {
            dbg("sync: control websocket connected");
            resetMemorySyncState();
            // (Re)sync the preview to the editor's current cursor.
            QTimer::singleShot(100, this, [this]() {
                sendCurrentCursor();
            });
        });
        connect(m_ws, &QWebSocket::textMessageReceived, this, &TypstPreviewPart::handleControlMessage);
        connect(m_ws, &QWebSocket::disconnected, this, [this]() {
            dbg("sync: control websocket disconnected");
            resetMemorySyncState();
        });
        connect(m_ws, &QWebSocket::errorOccurred, this, [](QAbstractSocket::SocketError) {
            dbg("sync: control websocket error");
        });
    }
    if (m_ws->state() == QAbstractSocket::UnconnectedState) {
        m_ws->open(QUrl(QStringLiteral("ws://127.0.0.1:%1").arg(kControlPort)));
    }
}

void TypstPreviewPart::handleControlMessage(const QString &message)
{
    const QJsonDocument jd = QJsonDocument::fromJson(message.toUtf8());
    if (!jd.isObject()) {
        return;
    }
    const QJsonObject o = jd.object();
    const QString event = o.value(QStringLiteral("event")).toString();
    dbg("sync: recv control message: %s", message.left(200).toUtf8().constData());

    if (event == QLatin1String("editorScrollTo")) {
        // User clicked in the preview: jump to the source location.
        const QJsonArray start = o.value(QStringLiteral("start")).toArray();
        if (start.size() >= 2) {
            editorScrollTo(o.value(QStringLiteral("filepath")).toString(), start.at(0).toInt(), start.at(1).toInt());
        }
    } else if (event == QLatin1String("compileStatus")) {
        // The scroll guard keeps the preview position stable across renders,
        // so no extra cursor resend is needed after every compile.
        Q_UNUSED(o);
    } else if (event == QLatin1String("syncEditorChanges")) {
        // The standalone preview server asks for unsaved in-memory buffers
        // when the editor connects. Send every modified open document so
        // tinymist shadows the disk files with the current Kate buffers.
        m_memoryFilesSynced = true;
        m_shadowPaths.clear();
        QJsonObject files;
        const auto docs = openDocuments();
        for (KTextEditor::Document *d : docs) {
            if (!d || !d->isModified()) {
                continue;
            }
            const QString path = memoryPathForDocument(d);
            if (!path.isEmpty()) {
                files.insert(path, d->text());
            }
        }
        if (!files.isEmpty()) {
            for (auto it = files.constBegin(); it != files.constEnd(); ++it) {
                m_shadowPaths.insert(it.key());
            }
            const QJsonObject reply{
                {QStringLiteral("event"), QStringLiteral("syncMemoryFiles")},
                {QStringLiteral("files"), files},
            };
            dbg("sync: send syncMemoryFiles (%d files)", int(files.size()));
            m_ws->sendTextMessage(QString::fromUtf8(QJsonDocument(reply).toJson(QJsonDocument::Compact)));
        }
    }
}

void TypstPreviewPart::resetMemorySyncState()
{
    m_memoryFilesSynced = false;
    m_shadowPaths.clear();
}

void TypstPreviewPart::setupMemorySync()
{
    auto *editor = KTextEditor::Editor::instance();
    auto *app = editor ? editor->application() : nullptr;
    if (app && !m_memoryAppConnected) {
        m_memoryAppConnected = true;
        connect(app, &KTextEditor::Application::documentCreated, this,
                [this](KTextEditor::Document *d) {
                    attachMemoryDocument(d);
                });
        connect(app, &KTextEditor::Application::documentWillBeDeleted, this,
                [this](KTextEditor::Document *d) {
                    removeMemoryFile(memoryPathForDocument(d));
                });
    }
    const auto docs = openDocuments();
    for (KTextEditor::Document *d : docs) {
        attachMemoryDocument(d);
    }
}

QList<KTextEditor::Document *> TypstPreviewPart::openDocuments() const
{
    QList<KTextEditor::Document *> docs;
    auto add = [&docs](KTextEditor::Document *d) {
        if (d && !docs.contains(d)) {
            docs.append(d);
        }
    };
    auto *editor = KTextEditor::Editor::instance();
    auto *app = editor ? editor->application() : nullptr;
    if (app) {
        const auto list = app->documents();
        for (KTextEditor::Document *d : list) {
            add(d);
        }
    }
    // Fallback for hosts that don't expose all documents via
    // KTextEditor::Application (and for test harnesses).
    const auto widgets = QApplication::allWidgets();
    for (QWidget *w : widgets) {
        if (auto *v = qobject_cast<KTextEditor::View *>(w)) {
            add(v->document());
        }
    }
    return docs;
}

QString TypstPreviewPart::memoryPathForDocument(KTextEditor::Document *doc) const
{
    if (!doc) {
        return {};
    }
    const QUrl u = doc->url();
    if (!u.isLocalFile()) {
        return {};
    }
    const QString local = u.toLocalFile();
    if (local.isEmpty()) {
        return {};
    }
    if (m_editorDoc && doc == m_editorDoc && !m_serverFile.isEmpty()) {
        return m_serverFile;
    }
    return QFileInfo(local).absoluteFilePath();
}

void TypstPreviewPart::attachMemoryDocument(KTextEditor::Document *doc)
{
    if (!doc || m_memoryAttachedDocs.contains(doc)) {
        return;
    }
    m_memoryAttachedDocs.insert(doc);
    connect(doc, &KTextEditor::Document::textChanged, this, [this](KTextEditor::Document *d) {
        const QString path = memoryPathForDocument(d);
        if (!path.isEmpty()) {
            scheduleMemoryUpdate(path, d);
        }
    });
    connect(doc, &KTextEditor::Document::modifiedChanged, this, [this](KTextEditor::Document *d) {
        const QString path = memoryPathForDocument(d);
        if (!path.isEmpty() && !d->isModified()) {
            removeMemoryFile(path);
        }
    });
    connect(doc, &KTextEditor::Document::documentSavedOrUploaded, this,
            [this](KTextEditor::Document *d, bool) {
                const QString path = memoryPathForDocument(d);
                if (!path.isEmpty()) {
                    removeMemoryFile(path);
                }
            });
    connect(doc, &KTextEditor::Document::aboutToClose, this, [this](KTextEditor::Document *d) {
        const QString path = memoryPathForDocument(d);
        if (!path.isEmpty()) {
            removeMemoryFile(path);
        }
    });
    connect(doc, &QObject::destroyed, this, [this, doc]() {
        m_memoryAttachedDocs.remove(doc);
    });
}

void TypstPreviewPart::scheduleMemoryUpdate(const QString &path, KTextEditor::Document *doc)
{
    if (path.isEmpty() || !doc) {
        return;
    }
    if (!m_ws || m_ws->state() != QAbstractSocket::ConnectedState || !m_memoryFilesSynced) {
        // syncEditorChanges will include the current dirty buffers once the
        // control-plane connection is established.
        return;
    }
    if (!doc->isModified()) {
        removeMemoryFile(path);
        return;
    }
    const QJsonObject files{
        {path, doc->text()},
    };
    m_shadowPaths.insert(path);
    const QJsonObject message{
        {QStringLiteral("event"), QStringLiteral("updateMemoryFiles")},
        {QStringLiteral("files"), files},
    };
    dbg("sync: send updateMemoryFiles (%d files)", int(files.size()));
    m_ws->sendTextMessage(QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact)));
}

void TypstPreviewPart::removeMemoryFile(const QString &path)
{
    if (path.isEmpty()) {
        return;
    }
    if (!m_shadowPaths.contains(path)) {
        return;
    }
    m_shadowPaths.remove(path);
    sendRemoveMemoryFiles(QStringList{path});
}

void TypstPreviewPart::sendRemoveMemoryFiles(const QStringList &paths)
{
    if (paths.isEmpty() || !m_ws || m_ws->state() != QAbstractSocket::ConnectedState || !m_memoryFilesSynced) {
        return;
    }
    QJsonArray files;
    for (const QString &path : paths) {
        files.append(path);
    }
    const QJsonObject message{
        {QStringLiteral("event"), QStringLiteral("removeMemoryFiles")},
        {QStringLiteral("files"), files},
    };
    dbg("sync: send removeMemoryFiles (%d files)", int(paths.size()));
    m_ws->sendTextMessage(QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact)));
}

void TypstPreviewPart::detachEditorSync()
{
    clearSyncHighlight();
    for (const QMetaObject::Connection &c : std::as_const(m_editorConnections)) {
        QObject::disconnect(c);
    }
    m_editorConnections.clear();
    m_editorDoc = nullptr;
}

void TypstPreviewPart::setupEditorSync()
{
    detachEditorSync();
    if (m_serverFile.isEmpty()) {
        return;
    }
    const QString target = QFileInfo(m_serverFile).canonicalFilePath();
    if (target.isEmpty()) {
        return;
    }
    auto *editor = KTextEditor::Editor::instance();
    auto *app = editor ? editor->application() : nullptr;
    dbg("sync: setupEditorSync file=%s editor=%p app=%p docs=%d", qPrintable(m_serverFile), (void *)editor, (void *)app, app ? int(app->documents().size()) : -1);

    auto matches = [&target](KTextEditor::Document *d) {
        if (!d) {
            return false;
        }
        const QUrl u = d->url();
        return u.isLocalFile() && !u.toLocalFile().isEmpty() && QFileInfo(u.toLocalFile()).canonicalFilePath() == target;
    };

    KTextEditor::Document *doc = nullptr;
    if (app) {
        const auto docs = app->documents();
        for (KTextEditor::Document *d : docs) {
            if (matches(d)) {
                doc = d;
                break;
            }
        }
    }
    if (!doc) {
        // Hosts that don't list their documents through KTextEditor::Application:
        // look for a KTextEditor view in this process instead.
        const auto widgets = QApplication::allWidgets();
        for (QWidget *w : widgets) {
            if (auto *v = qobject_cast<KTextEditor::View *>(w)) {
                if (matches(v->document())) {
                    doc = v->document();
                    break;
                }
            }
        }
    }
    dbg("sync: matching doc=%p views=%d", (void *)doc, doc ? int(doc->views().size()) : -1);
    if (!doc) {
        return;
    }

    m_editorDoc = doc;
    m_editorConnections << connect(doc, &KTextEditor::Document::viewCreated, this,
                                   [this](KTextEditor::Document *, KTextEditor::View *view) {
                                       attachView(view);
                                   });
    m_editorConnections << connect(doc, &QObject::destroyed, this, [this]() {
        detachEditorSync();
    });
    const auto views = doc->views();
    for (KTextEditor::View *v : views) {
        attachView(v);
    }
}

void TypstPreviewPart::attachView(KTextEditor::View *view)
{
    if (!view) {
        return;
    }
    // Sync only on cursor changes (mouse clicks, keyboard cursor movement);
    // plain wheel scrolling of the editor does not move the preview.
    m_editorConnections << connect(view, &KTextEditor::View::cursorPositionChanged, this,
                                   [this](KTextEditor::View *, const KTextEditor::Cursor &pos) {
                                       if (m_suppressPanelSync) {
                                           return;
                                       }
                                       dbg("sync: cursorPositionChanged %d,%d", pos.line(), pos.column());
                                       schedulePanelSync(pos.line(), pos.column());
                                   });
}

void TypstPreviewPart::schedulePanelSync(int line, int column)
{
    if (line < 0 || column < 0 || m_serverFile.isEmpty()) {
        return;
    }
    m_pendingLine = line;
    m_pendingColumn = column;
    if (m_syncTimer) {
        m_syncTimer->start();
    }
}

void TypstPreviewPart::sendPanelScroll(int line, int column)
{
    if (line < 0 || column < 0 || !m_ws || m_ws->state() != QAbstractSocket::ConnectedState) {
        dbg("sync: skip sendPanelScroll line=%d col=%d ws=%d", line, column, m_ws ? int(m_ws->state()) : -1);
        return;
    }
    if (m_editorDoc) {
        const int lineCount = m_editorDoc->lines();
        if (lineCount <= 0) {
            return;
        }
        line = qBound(0, line, lineCount - 1);
        const int refined = refineSyncColumn(m_editorDoc->line(line), column);
        if (refined < 0) {
            return; // no text on this line to anchor the preview scroll
        }
        column = refined;
    }
    const QJsonObject request{
        {QStringLiteral("event"), QStringLiteral("panelScrollTo")},
        {QStringLiteral("filepath"), m_serverFile},
        {QStringLiteral("line"), line},
        {QStringLiteral("character"), column},
    };
    dbg("sync: send panelScrollTo line=%d column=%d", line, column);
    m_ws->sendTextMessage(QString::fromUtf8(QJsonDocument(request).toJson(QJsonDocument::Compact)));
}

void TypstPreviewPart::sendCurrentCursor()
{
    if (!m_editorDoc) {
        return;
    }
    const auto views = m_editorDoc->views();
    KTextEditor::View *view = nullptr;
    for (KTextEditor::View *v : views) {
        if (v && v->hasFocus()) {
            view = v;
            break;
        }
    }
    if (!view && !views.isEmpty()) {
        view = views.constFirst();
    }
    if (!view) {
        return;
    }
    const KTextEditor::Cursor pos = view->cursorPosition();
    sendPanelScroll(pos.line(), pos.column());
}

void TypstPreviewPart::editorScrollTo(const QString &filepath, int line, int column)
{
    if (filepath.isEmpty() || line < 0 || column < 0) {
        return;
    }
    auto *editor = KTextEditor::Editor::instance();
    auto *app = editor ? editor->application() : nullptr;
    dbg("sync: editorScrollTo file=%s line=%d col=%d", qPrintable(filepath), line, column);
    const QString target = QFileInfo(filepath).canonicalFilePath();
    auto matchesFile = [&](KTextEditor::Document *d) {
        if (!d) {
            return false;
        }
        const QUrl u = d->url();
        if (!u.isLocalFile()) {
            return false;
        }
        const QString local = u.toLocalFile();
        return !local.isEmpty()
            && (local == filepath || (!target.isEmpty() && QFileInfo(local).canonicalFilePath() == target));
    };

    KTextEditor::Document *doc = nullptr;
    if (app) {
        const auto docs = app->documents();
        for (KTextEditor::Document *d : docs) {
            if (matchesFile(d)) {
                doc = d;
                break;
            }
        }
    }

    KTextEditor::View *view = nullptr;
    auto *mainWindow = (app && !app->mainWindows().isEmpty()) ? app->mainWindows().constFirst() : nullptr;
    if (doc) {
        if (mainWindow) {
            view = mainWindow->activateView(doc);
        }
        if (!view && !doc->views().isEmpty()) {
            view = doc->views().constFirst();
        }
    } else if (mainWindow && QFileInfo::exists(filepath)) {
        // Click landed in an included/imported file that is not open yet.
        view = mainWindow->openUrl(QUrl::fromLocalFile(filepath));
    }
    if (!view) {
        // Fallback for hosts that don't expose their documents through
        // KTextEditor::Application.
        const auto widgets = QApplication::allWidgets();
        for (QWidget *w : widgets) {
            if (auto *v = qobject_cast<KTextEditor::View *>(w)) {
                if (doc ? v->document() == doc : matchesFile(v->document())) {
                    view = v;
                    break;
                }
            }
        }
    }
    if (!view) {
        return;
    }

    m_suppressPanelSync = true;
    const KTextEditor::Cursor cursor(line, column);
    view->setCursorPosition(cursor);
    // Center the synced position vertically instead of pinning it to the top
    // (setScrollPosition puts its argument at the top of the view).
    const int displayed = qMax(1, view->lastDisplayedLine() - view->firstDisplayedLine() + 1);
    int topLine = line - displayed / 2;
    const KTextEditor::Cursor maxScroll = view->maxScrollPosition();
    if (maxScroll.isValid() && maxScroll.line() >= 0) {
        topLine = qMin(topLine, maxScroll.line());
    }
    topLine = qMax(0, topLine);
    view->setScrollPosition(KTextEditor::Cursor(topLine, 0));
    view->setFocus();
    highlightSyncPosition(view, line);
    m_suppressPanelSync = false;
}

void TypstPreviewPart::clearSyncHighlight()
{
    ++m_syncHighlightGeneration;
    if (m_syncHighlight) {
        if (m_syncHighlightDoc) {
            delete m_syncHighlight;
        }
        m_syncHighlight = nullptr;
    }
    m_syncHighlightDoc = nullptr;
}

void TypstPreviewPart::highlightSyncPosition(KTextEditor::View *view, int line)
{
    clearSyncHighlight();
    if (!view) {
        return;
    }
    KTextEditor::Document *doc = view->document();
    if (!doc || line < 0 || line >= doc->lines()) {
        return;
    }
    const int len = doc->lineLength(line);
    if (len <= 0) {
        return;
    }
    KTextEditor::MovingRange *range = doc->newMovingRange(KTextEditor::Range(line, 0, line, len));
    if (!range) {
        return;
    }
    auto attrib = KTextEditor::Attribute::Ptr(new KTextEditor::Attribute());
    attrib->setBackground(QColor(255, 214, 10, 96));
    attrib->setBackgroundFillWhitespace(true);
    range->setView(view);
    range->setAttributeOnlyForViews(true);
    range->setAttribute(attrib);
    m_syncHighlight = range;
    m_syncHighlightDoc = doc;
    const int generation = ++m_syncHighlightGeneration;
    QTimer::singleShot(1600, this, [this, generation]() {
        if (generation == m_syncHighlightGeneration) {
            clearSyncHighlight();
        }
    });
}

K_PLUGIN_CLASS_WITH_JSON(TypstPreviewPart, "typstpreviewpart.json")

#include "typstpreviewpart.moc"
