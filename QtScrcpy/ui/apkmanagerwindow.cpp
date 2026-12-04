#include "apkmanagerwindow.h"

#include <QtGui/private/qzipreader_p.h>

#include <QAction>
#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QCloseEvent>
#include <QColor>
#include <QCoreApplication>
#include <QDataStream>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QLinearGradient>
#include <QPainter>
#include <QFileInfo>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>

#include "adbprocess.h"
#include "apkparser.h"
#include "config.h"

namespace
{
    constexpr int COL_NAME = 0;
    constexpr int COL_PKG = 1;
    constexpr int COL_VERSION = 2;
    constexpr int COL_ACTIONS = 3;
    constexpr int ROLE_PKG = Qt::UserRole + 1;

    // 首次加载并发度：无线链路上 4 个大 APK 并发 pull 会互相排队导致 60s 超时，
    // 表现为大批应用只显示包名。降到 2 并把 pull 超时提到 3 分钟。
    constexpr int MAX_CONCURRENT_PARSES = 6;
    constexpr int MAX_CONCURRENT_ICON_LOADS = 4; // 图标阶段刻意比名称阶段慢，避免占满无线链路
    constexpr int APK_PULL_TIMEOUT_MS = 180000;
    constexpr quint32 APK_CACHE_MAGIC = 0x41504B43; // "APKC"
    constexpr quint32 APK_CACHE_VERSION = 2; // v2 增加 iconPaths/iconLoaded，支持名称与图标分阶段缓存
    constexpr quint32 ICON_CACHE_MAGIC = 0x4149434E; // "AICN"
    constexpr quint32 ICON_CACHE_VERSION = 1;

    // ---- 磁盘缓存与解析的共享工具：APK 管理窗口与连接时后台预热共用，保证缓存格式一致 ----

    QString apkCacheFilePath(const QString &serial)
    {
        const QString safe = QString(serial).replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")),
                                                     QStringLiteral("_"));
        return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
               + QStringLiteral("/apkmanager_cache/") + safe + QStringLiteral(".bin");
    }

    void readDiskCache(const QString &serial, QMap<QString, ApkAppInfo> &out)
    {
        QFile file(apkCacheFilePath(serial));
        if (!file.open(QIODevice::ReadOnly)) {
            return;
        }
        QDataStream in(&file);
        in.setVersion(QDataStream::Qt_5_15);
        quint32 magic = 0, version = 0;
        in >> magic >> version;
        if (in.status() != QDataStream::Ok || magic != APK_CACHE_MAGIC || (version != 1 && version != 2)) {
            return;
        }
        quint32 count = 0;
        in >> count;
        for (quint32 i = 0; i < count && in.status() == QDataStream::Ok; ++i) {
            QString pkg, label, ver;
            QImage image;
            in >> pkg >> label >> ver >> image;
            if (in.status() != QDataStream::Ok) {
                break;
            }
            if (pkg.isEmpty()) {
                continue;
            }
            ApkAppInfo info;
            info.label = label;
            info.version = ver;
            if (!image.isNull()) {
                info.icon = QPixmap::fromImage(image);
            }
            if (version >= 2) {
                QStringList iconPaths;
                bool iconLoaded = false;
                in >> iconPaths >> iconLoaded;
                if (in.status() != QDataStream::Ok) {
                    break;
                }
                info.iconPaths = iconPaths;
                info.iconLoaded = iconLoaded || !image.isNull();
            } else {
                // v1 没有图标完成标记；有图即视为完成，无图留给阶段二重取一次。
                info.iconLoaded = !image.isNull();
            }
            info.parsed = true;
            // 旧版本把解析失败（名称=包名、版本为空）也标成成功写盘，
            // 导致弱网下一批 pull 失败的包永久停留在占位展示。这里识别并重试。
            if (label == pkg && ver.isEmpty()) {
                info.parsed = false;
            }
            out.insert(pkg, info);
        }
    }

    void writeDiskCache(const QString &serial, const QMap<QString, ApkAppInfo> &cache)
    {
        const QString path = apkCacheFilePath(serial);
        QDir().mkpath(QFileInfo(path).absolutePath());
        const QString tmp = path + QStringLiteral(".tmp");
        QFile file(tmp);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            return;
        }
        QDataStream out(&file);
        out.setVersion(QDataStream::Qt_5_15);
        out << APK_CACHE_MAGIC << APK_CACHE_VERSION;
        quint32 count = 0;
        for (auto it = cache.constBegin(); it != cache.constEnd(); ++it) {
            if (it.value().parsed) {
                ++count;
            }
        }
        out << count;
        for (auto it = cache.constBegin(); it != cache.constEnd(); ++it) {
            const ApkAppInfo &info = it.value();
            if (!info.parsed) {
                continue;
            }
            out << it.key() << info.label << info.version << info.icon.toImage()
                << info.iconPaths << info.iconLoaded;
        }
        file.close();
        QFile::remove(path);
        QFile::rename(tmp, path);
    }

    QString globalIconCacheFilePath()
    {
        return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
               + QStringLiteral("/apkmanager_icons.bin");
    }

    void readGlobalIconCache(QMap<QString, QPixmap> &out)
    {
        QFile file(globalIconCacheFilePath());
        if (!file.open(QIODevice::ReadOnly)) {
            return;
        }
        QDataStream in(&file);
        in.setVersion(QDataStream::Qt_5_15);
        quint32 magic = 0, version = 0;
        in >> magic >> version;
        if (in.status() != QDataStream::Ok || magic != ICON_CACHE_MAGIC || version != ICON_CACHE_VERSION) {
            return;
        }
        quint32 count = 0;
        in >> count;
        for (quint32 i = 0; i < count && in.status() == QDataStream::Ok; ++i) {
            QString pkg;
            QImage image;
            in >> pkg >> image;
            if (pkg.isEmpty() || image.isNull()) {
                continue;
            }
            out.insert(pkg, QPixmap::fromImage(image));
        }
    }

    void writeGlobalIconCache(const QMap<QString, QPixmap> &cache)
    {
        const QString path = globalIconCacheFilePath();
        QDir().mkpath(QFileInfo(path).absolutePath());
        const QString tmp = path + QStringLiteral(".tmp");
        QFile file(tmp);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            return;
        }
        QDataStream out(&file);
        out.setVersion(QDataStream::Qt_5_15);
        out << ICON_CACHE_MAGIC << ICON_CACHE_VERSION << quint32(cache.size());
        for (auto it = cache.constBegin(); it != cache.constEnd(); ++it) {
            out << it.key() << it.value().toImage();
        }
        file.close();
        QFile::remove(path);
        QFile::rename(tmp, path);
    }

    QPixmap apkDefaultIcon()
    {
        static const QPixmap pm = []() {
            const int side = 36;
            QPixmap p(side, side);
            p.fill(Qt::transparent);
            QPainter painter(&p);
            painter.setRenderHint(QPainter::Antialiasing, true);
            QLinearGradient grad(0, 0, side, side);
            grad.setColorAt(0.0, QColor(86, 156, 255));
            grad.setColorAt(1.0, QColor(111, 86, 214));
            painter.setPen(Qt::NoPen);
            painter.setBrush(grad);
            painter.drawRoundedRect(QRect(1, 1, side - 2, side - 2), 9, 9);
            painter.setPen(QColor(255, 255, 255, 230));
            QFont font = painter.font();
            font.setBold(true);
            font.setPointSize(11);
            painter.setFont(font);
            painter.drawText(QRect(1, 1, side - 2, side - 2), Qt::AlignCenter, QStringLiteral("APK"));
            painter.end();
            return p;
        }();
        return pm;
    }

    ApkAppInfo apkFallbackInfo(const QString &pkg)
    {
        ApkAppInfo info;
        info.label = pkg;
        info.icon = apkDefaultIcon();
        // 失败结果不算解析完成：不写磁盘缓存，下次打开或刷新时自动重试。
        // 否则弱网/超时期间失败的包会带上占位图标永久停留在列表里。
        info.parsed = false;
        return info;
    }

    // 解析单个已拉取的 apk：纯 Qt 内部实现，不依赖主机 aapt/tar
    ApkAppInfo apkParseFile(const QString &pkg, const QString &localApk)
    {
        ApkAppInfo info = apkFallbackInfo(pkg);
        const ApkMeta meta = parseApkMetaFile(localApk);
        if (!meta.parsed) {
            return info;
        }
        info.parsed = true;
        if (!meta.label.isEmpty()) info.label = meta.label;
        if (!meta.version.isEmpty()) info.version = meta.version;
        info.iconPaths = meta.iconPaths;
        if (!meta.icon.isNull()) info.icon = QPixmap::fromImage(meta.icon);
        info.iconLoaded = !meta.icon.isNull();
        return info;
    }

    // 兼容 pm list packages[-3] 与 pm list packages -3 -f（后者同时给出 APK 路径）
    QStringList apkParsePkgList(const QString &out, QHash<QString, QString> *paths = nullptr)
    {
        QStringList pkgs;
        const QStringList lines = out.split('\n', Qt::SkipEmptyParts);
        for (const QString &raw : lines) {
            const QString line = raw.trimmed();
            if (!line.startsWith(QStringLiteral("package:"))) {
                continue;
            }
            const QString body = line.mid(QStringLiteral("package:").size()).trimmed();
            QString pkg = body;
            if (paths && body.contains(QLatin1Char('='))) {
                const int eq = body.lastIndexOf(QLatin1Char('='));
                const QString path = body.left(eq);
                pkg = body.mid(eq + 1).trimmed();
                if (!path.isEmpty() && !pkg.isEmpty()) {
                    paths->insert(pkg, path);
                }
            }
            if (!pkg.isEmpty()) pkgs.append(pkg);
        }
        pkgs.removeDuplicates();
        return pkgs;
    }

    // ---- 批量元数据：把设备端 gzip 流包装成内存 ZIP，借 Qt 自带 QZipReader 解压，无需主机 gzip/zlib ----
    static void put16(QByteArray &buf, quint16 v)
    {
        buf.append(char(v & 0xff));
        buf.append(char((v >> 8) & 0xff));
    }

    static void put32(QByteArray &buf, quint32 v)
    {
        for (int i = 0; i < 4; ++i) buf.append(char((v >> (8 * i)) & 0xff));
    }

    static quint32 readLe32(const char *p)
    {
        quint32 v = 0;
        for (int i = 0; i < 4; ++i) v |= (quint32(quint8(p[i])) << (8 * i));
        return v;
    }

    bool inflateGzipPayload(const QByteArray &gz, QByteArray *out)
    {
        if (!out || gz.size() < 18 || quint8(gz[0]) != 0x1f || quint8(gz[1]) != 0x8b || quint8(gz[2]) != 8) {
            return false;
        }
        const int flg = quint8(gz[3]);
        int pos = 10;
        if (flg & 0x04) { // extra
            if (pos + 2 > gz.size()) return false;
            const int xlen = quint8(gz[pos]) | (quint8(gz[pos + 1]) << 8);
            pos += 2 + xlen;
        }
        auto skipZeros = [&gz, &pos]() {
            while (pos < gz.size() && gz[pos] != 0) ++pos;
            if (pos < gz.size()) ++pos;
        };
        if (flg & 0x08) skipZeros(); // original name
        if (flg & 0x10) skipZeros(); // comment
        if (flg & 0x02) pos += 2;    // header crc
        if (pos + 8 > gz.size()) return false;

        const char *trailer = gz.constData() + gz.size() - 8;
        const quint32 crc = readLe32(trailer);
        const quint32 usize = readLe32(trailer + 4);
        const QByteArray deflate = gz.mid(pos, gz.size() - 8 - pos);
        const QByteArray name("payload");

        QByteArray zip;
        zip.reserve(30 + name.size() + deflate.size() + 46 + name.size() + 22);
        put32(zip, 0x04034b50);
        put16(zip, 20); put16(zip, 0); put16(zip, 8); put16(zip, 0); put16(zip, 0);
        put32(zip, crc); put32(zip, quint32(deflate.size())); put32(zip, usize);
        put16(zip, quint16(name.size())); put16(zip, 0);
        zip.append(name);
        zip.append(deflate);
        const quint32 cdOffset = quint32(zip.size());
        put32(zip, 0x02014b50);
        put16(zip, 20); put16(zip, 20); put16(zip, 0); put16(zip, 8); put16(zip, 0); put16(zip, 0);
        put32(zip, crc); put32(zip, quint32(deflate.size())); put32(zip, usize);
        put16(zip, quint16(name.size())); put16(zip, 0); put16(zip, 0);
        put16(zip, 0); put16(zip, 0); put32(zip, 0); put32(zip, 0);
        zip.append(name);
        const quint32 cdSize = quint32(zip.size()) - cdOffset;
        put32(zip, 0x06054b50);
        put16(zip, 0); put16(zip, 0); put16(zip, 1); put16(zip, 1);
        put32(zip, cdSize); put32(zip, cdOffset); put16(zip, 0);

        QBuffer buffer(&zip);
        buffer.open(QIODevice::ReadOnly);
        QZipReader reader(&buffer);
        if (reader.status() != QZipReader::NoError) {
            return false;
        }
        *out = reader.fileData(QStringLiteral("payload"));
        return true;
    }

    void parseTarEntries(const QByteArray &tar, QMap<QString, QByteArray> &files)
    {
        int pos = 0;
        while (pos + 512 <= tar.size()) {
            const char *h = tar.constData() + pos;
            bool allZero = true;
            for (int i = 0; i < 512; ++i) {
                if (h[i] != 0) { allZero = false; break; }
            }
            if (allZero) break;
            int nameLen = 0;
            while (nameLen < 100 && h[nameLen] != 0) ++nameLen;
            QString name = QString::fromUtf8(h, nameLen);
            while (name.startsWith(QLatin1String("./"))) name.remove(0, 2);
            bool ok = false;
            const quint64 size = QByteArray(h + 124, 12).trimmed().toULongLong(&ok, 8);
            if (!ok || size > quint64(tar.size() - pos - 512)) break;
            const char type = h[156];
            pos += 512;
            if (type == '0' || type == '\0') {
                files.insert(name, tar.mid(pos, int(size)));
            }
            pos += int((size + 511) / 512) * 512;
        }
    }

    // 连接设备时的后台预热 worker：无 UI、无 Q_OBJECT（用 std::function 回调），
    // 复用上面的共享工具完成 list -> pm path -> pull -> 内部解析 -> 写磁盘缓存。
    // 自管理生命周期：全部完成后 deleteLater()；进程内同一 serial 只跑一次。
    class ApkCacheWarmer : public QObject
    {
    public:
        ApkCacheWarmer(const QString &serial, QObject *parent = nullptr)
            : QObject(parent), m_serial(serial)
        {
            m_workDir = QDir::tempPath() + QStringLiteral("/qtscrcpy_apkwarm_")
                        + QString::number(QCoreApplication::applicationPid()) + QStringLiteral("_")
                        + QString(serial).replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")),
                                                  QStringLiteral("_"));
            QDir().mkpath(m_workDir);
        }

        ~ApkCacheWarmer() override
        {
            QDir dir(m_workDir);
            if (dir.exists()) {
                dir.removeRecursively();
            }
        }

        void start()
        {
            adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("pm")
                     << QStringLiteral("list") << QStringLiteral("packages") << QStringLiteral("-3") << QStringLiteral("-f"),
                     15000,
                     [this](bool ok, bool timedOut, const QString &out) {
                         if (!ok || timedOut) {
                             finish();
                             return;
                         }
                         m_queue = apkParsePkgList(out);
                         if (m_queue.isEmpty()) {
                             finish();
                             return;
                         }
                         // 已缓存且已解析的包直接跳过，只补新增/未解析的
                         QMap<QString, ApkAppInfo> existing;
                         readDiskCache(m_serial, existing);
                         QStringList todo;
                         for (const QString &pkg : m_queue) {
                             if (existing.contains(pkg) && existing.value(pkg).parsed) {
                                 m_cache.insert(pkg, existing.value(pkg));
                             } else {
                                 todo.append(pkg);
                             }
                         }
                         if (todo.isEmpty()) {
                             finish();
                             return;
                         }
                         m_queue = todo;
                         while (m_active < MAX_CONCURRENT_PARSES && !m_queue.isEmpty()) {
                             parseOne(m_queue.takeFirst());
                         }
                     });
        }

    private:
        void adbAsync(const QStringList &args, int timeoutMs,
                      const std::function<void(bool, bool, const QString &)> &done)
        {
            auto *adb = new qsc::AdbProcess(this);
            adb->executeWithTimeout(m_serial, args, timeoutMs,
                                    [adb, done](bool ok, bool timedOut, const QString &out) {
                                        if (done) done(ok, timedOut, out);
                                        adb->deleteLater();
                                    });
        }

        void parseOne(const QString &pkg)
        {
            ++m_active;
            adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("pm")
                     << QStringLiteral("path") << pkg,
                     15000,
                     [this, pkg](bool ok, bool timedOut, const QString &out) {
                         QString devicePath;
                         const QStringList lines = out.split('\n', Qt::SkipEmptyParts);
                         for (const QString &raw : lines) {
                             const QString line = raw.trimmed();
                             if (line.startsWith(QStringLiteral("package:"))) {
                                 devicePath = line.mid(QStringLiteral("package:").size()).trimmed();
                                 break;
                             }
                         }
                         if (!ok || timedOut || devicePath.isEmpty()) {
                             m_cache.insert(pkg, apkFallbackInfo(pkg));
                             oneFinished();
                             return;
                         }
                         const QString safe = QString(pkg).replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")),
                                                                    QStringLiteral("_"));
                         const QString localApk = m_workDir + QStringLiteral("/") + safe + QStringLiteral(".apk");
                         QFile::remove(localApk);
                         adbAsync(QStringList() << QStringLiteral("pull") << devicePath << localApk,
                                  APK_PULL_TIMEOUT_MS,
                                  [this, pkg, localApk](bool pullOk, bool pullTimedOut, const QString &) {
                                      const ApkAppInfo info = (pullOk && !pullTimedOut)
                                                              ? apkParseFile(pkg, localApk)
                                                              : apkFallbackInfo(pkg);
                                      QFile::remove(localApk);
                                      m_cache.insert(pkg, info);
                                      oneFinished();
                                  });
                     });
        }

        void oneFinished()
        {
            --m_active;
            if (!m_queue.isEmpty()) {
                parseOne(m_queue.takeFirst());
                return;
            }
            if (m_active == 0) {
                finish();
            }
        }

        void finish()
        {
            if (!m_cache.isEmpty()) {
                writeDiskCache(m_serial, m_cache);
            }
            deleteLater();
        }

        QString m_serial;
        QString m_workDir;
        QStringList m_queue;
        QMap<QString, ApkAppInfo> m_cache;
        int m_active = 0;
    };

    // 进程内去重：同一 serial 只预热一次，重复连接/多窗口不会叠加 adb
    QSet<QString> &warmedSerials()
    {
        static QSet<QString> set;
        return set;
    }
}

void ApkManagerWindow::warmUpCache(const QString &serial)
{
    if (serial.isEmpty() || warmedSerials().contains(serial)) {
        return;
    }
    warmedSerials().insert(serial);
    auto *warmer = new ApkCacheWarmer(serial);
    warmer->start();
}

void ApkManagerWindow::clearWarmedCache(const QString &serial)
{
    warmedSerials().remove(serial);
}

ApkManagerWindow::ApkManagerWindow(const QString &serial, QWidget *parent)
    : QWidget(parent, Qt::Tool), m_serial(serial)
{
    m_localApkDir = QDir::tempPath() + QStringLiteral("/qtscrcpy_apkmanager_")
                    + QString::number(QCoreApplication::applicationPid());
    QDir().mkpath(m_localApkDir);
    buildUi();
    retranslateUi();
    loadDiskCache(); // 先恢复磁盘缓存，首次展示即可命中，避免重复 pull
    loadGlobalIconCache(); // 图标按包名长期缓存，打开即显示已缓存图标
    startLoad(false);
}

ApkManagerWindow::~ApkManagerWindow()
{
    // 窗口可能在执行 adb 的过程中被关闭（WA_DeleteOnClose）。
    // 先让所有在飞回调失效，避免它们访问已释放的 this。
    *m_alive = false;
    saveDiskCache(); // 即使中途关闭窗口，也保留已解析的结果供下次秒开
    saveGlobalIconCache();
    // 清理本次拉取的临时 apk 与解出的图标
    QDir dir(m_localApkDir);
    if (dir.exists()) {
        for (const QString &name : dir.entryList(QDir::Files)) {
            dir.remove(name);
        }
        for (const QString &sub : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            dir.removeRecursively();
            break;
        }
        QDir().rmdir(m_localApkDir);
    }
}

void ApkManagerWindow::closeEvent(QCloseEvent *event)
{
    if (m_closing) {
        event->accept();
        return;
    }
    m_closing = true;
    // 立即失效所有在飞 adb 回调（它们只会读 *m_alive，不再触碰窗口成员），
    // 然后马上隐藏并删除窗口——绝不因为 adb 任务未完成而拖延关闭。
    *m_alive = false;
    saveDiskCache();
    saveGlobalIconCache();
    hide();
    event->accept();
    deleteLater();
}

void ApkManagerWindow::buildUi()
{
    // Qt::Tool 让窗口始终位于父窗口（投屏页面）之上；WindowStaysOnTopHint 保证层级稳定，
    // 保留最小/最大化按钮便于操作。
    setWindowFlags(windowFlags() | Qt::WindowMinMaxButtonsHint | Qt::WindowStaysOnTopHint);
    resize(1180, 620); // 加宽：包名要完整显示，不能被名称列挤掉
    setWindowTitle(tr("APK管理"));

    auto *root = new QVBoxLayout(this);

    m_table = new QTableWidget(this);
    m_table->setColumnCount(4);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->verticalHeader()->setVisible(false);
    m_table->horizontalHeader()->setStretchLastSection(false);
    // 名称列固定宽度（名称过长时 tooltip 显示全文），不再按内容自动撑宽——
    // 之前 ResizeToContents 会让长名称把包名列挤到显示不全。
    // 包名列按内容算宽，保证完整包名可见；剩余空间给版本号列吸收。
    m_table->horizontalHeader()->setSectionResizeMode(COL_NAME, QHeaderView::Interactive);
    m_table->horizontalHeader()->setSectionResizeMode(COL_PKG, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(COL_VERSION, QHeaderView::Stretch);
    m_table->setColumnWidth(COL_NAME, 220);
    // 操作列固定宽度（在 setupRowsForPackages 中按按钮实际文字宽度设置），保证按钮文字不被压缩
    m_table->horizontalHeader()->setSectionResizeMode(COL_ACTIONS, QHeaderView::Fixed);
    m_table->setAlternatingRowColors(true);
    m_table->setSortingEnabled(false);
    m_table->setIconSize(QSize(36, 36));
    // 右键菜单复制文本 + Ctrl+C 复制选中单元格
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    m_table->installEventFilter(this);
    connect(m_table, &QTableWidget::customContextMenuRequested,
            this, &ApkManagerWindow::onTableContextMenu);
    root->addWidget(m_table);

    auto *bottom = new QHBoxLayout();
    m_statusLabel = new QLabel(this);
    m_statusLabel->setMinimumWidth(10);
    bottom->addWidget(m_statusLabel, 1);
    // 模糊筛选：包名或图标名称任一包含关键字即显示
    m_filterEdit = new QLineEdit(this);
    m_filterEdit->setClearButtonEnabled(true);
    m_filterEdit->setFixedWidth(240);
    connect(m_filterEdit, &QLineEdit::textChanged, this, &ApkManagerWindow::onFilterTextChanged);
    bottom->addWidget(m_filterEdit);
    m_loadIconsBtn = new QPushButton(this);
    m_loadIconsBtn->setCursor(Qt::PointingHandCursor);
    connect(m_loadIconsBtn, &QPushButton::clicked, this, &ApkManagerWindow::onLoadIconsClicked);
    bottom->addWidget(m_loadIconsBtn);
    m_refreshBtn = new QPushButton(this);
    m_refreshBtn->setCursor(Qt::PointingHandCursor);
    connect(m_refreshBtn, &QPushButton::clicked, this, &ApkManagerWindow::onRefreshClicked);
    bottom->addWidget(m_refreshBtn);
    root->addLayout(bottom);
}

void ApkManagerWindow::retranslateUi()
{
    setWindowTitle(tr("APK管理"));
    m_table->setHorizontalHeaderLabels(QStringList()
                                       << tr("图标名称") << tr("包名") << tr("版本号") << tr("操作"));
    m_refreshBtn->setText(tr("刷新"));
    if (m_loadIconsBtn) {
        m_loadIconsBtn->setText(tr("加载图标"));
    }
    if (m_filterEdit) {
        m_filterEdit->setPlaceholderText(tr("筛选包名或名称…"));
    }
}

void ApkManagerWindow::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::LanguageChange) {
        retranslateUi();
    }
}

void ApkManagerWindow::setStatus(const QString &text)
{
    m_statusLabel->setText(text);
}

void ApkManagerWindow::setItemText(QTableWidgetItem *item, const QString &text)
{
    if (!item) {
        return;
    }
    item->setText(text);
    // 悬浮显示完整文本（单元格宽度不足时也能看到全文）
    item->setToolTip(text);
}

void ApkManagerWindow::onFilterTextChanged(const QString &text)
{
    Q_UNUSED(text);
    applyFilter();
}

void ApkManagerWindow::applyFilter()
{
    if (!m_filterEdit) {
        return;
    }
    const QString kw = m_filterEdit->text().trimmed();
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (kw.isEmpty()) {
            m_table->setRowHidden(row, false);
            continue;
        }
        auto *pkgItem = m_table->item(row, COL_PKG);
        auto *nameItem = m_table->item(row, COL_NAME);
        const QString pkg = pkgItem ? pkgItem->text() : QString();
        const QString name = nameItem ? nameItem->text() : QString();
        const bool match = pkg.contains(kw, Qt::CaseInsensitive) ||
                           name.contains(kw, Qt::CaseInsensitive);
        m_table->setRowHidden(row, !match);
    }
}

void ApkManagerWindow::copyText(const QString &text)
{
    if (text.isEmpty()) {
        return;
    }
    QApplication::clipboard()->setText(text);
    setStatus(tr("已复制到剪贴板"));
}

bool ApkManagerWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_table && event->type() == QEvent::KeyPress) {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        if (keyEvent->matches(QKeySequence::Copy)) {
            QTableWidgetItem *item = m_table->currentItem();
            if (item) {
                copyText(item->text());
            }
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ApkManagerWindow::onTableContextMenu(const QPoint &pos)
{
    QTableWidgetItem *item = m_table->itemAt(pos);
    if (!item) {
        return;
    }
    const int row = item->row();
    auto *nameItem = m_table->item(row, COL_NAME);
    auto *pkgItem = m_table->item(row, COL_PKG);
    auto *versionItem = m_table->item(row, COL_VERSION);
    const QString name = nameItem ? nameItem->text() : QString();
    const QString pkg = pkgItem ? pkgItem->text() : QString();
    const QString version = versionItem ? versionItem->text() : QString();

    QMenu menu(this);
    QAction *copyName = menu.addAction(tr("复制名称"));
    QAction *copyPkg = menu.addAction(tr("复制包名"));
    QAction *copyVersion = menu.addAction(tr("复制版本号"));
    menu.addSeparator();
    QAction *copyAll = menu.addAction(tr("复制整行"));

    QAction *chosen = menu.exec(m_table->viewport()->mapToGlobal(pos));
    if (chosen == copyName) {
        copyText(name);
    } else if (chosen == copyPkg) {
        copyText(pkg);
    } else if (chosen == copyVersion) {
        copyText(version);
    } else if (chosen == copyAll) {
        copyText(name + QStringLiteral("\t") + pkg + QStringLiteral("\t") + version);
    }
}

void ApkManagerWindow::parseMetaFromDeviceApk(const QString &pkg, const QString &devicePath, int generation,
                                               const std::function<void(const AppInfo &)> &done)
{
    const auto finish = [this, pkg, generation, done](const AppInfo &info) {
        if (generation == m_loadGeneration && done) done(info);
    };

    // 老设备没有 unzip/base64 时退回整包 pull：这一次就把图标带回来，不再进图标队列
    const auto fallbackToPull = [this, pkg, generation, finish, devicePath]() {
        const QString safe = QString(pkg).replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")),
                                                   QStringLiteral("_"));
        const QString localApk = m_localApkDir + QStringLiteral("/") + safe + QStringLiteral(".apk");
        QFile::remove(localApk);
        adbAsync(QStringList() << QStringLiteral("pull") << devicePath << localApk,
                 APK_PULL_TIMEOUT_MS,
                 [this, pkg, localApk, generation, finish](bool pullOk, bool pullTimedOut, const QString &) {
                     Q_UNUSED(pullTimedOut);
                     const AppInfo info = pullOk ? parseApk(pkg, localApk) : fallbackInfo(pkg);
                     QFile::remove(localApk);
                     finish(info);
                 });
    };

    // 阶段一只取 AndroidManifest.xml + resources.arsc：名称/版本先全量铺满，图标留到阶段二。
    adbExtractAsync(devicePath, QStringLiteral("AndroidManifest.xml"),
                    [this, pkg, devicePath, finish, fallbackToPull](bool ok, const QByteArray &manifest) {
                        if (!ok || manifest.isEmpty()) {
                            fallbackToPull();
                            return;
                        }
                        adbExtractAsync(devicePath, QStringLiteral("resources.arsc"),
                                        [this, pkg, manifest, finish, fallbackToPull]
                                        (bool arscOk, const QByteArray &arsc) {
                                            if (!arscOk) {
                                                fallbackToPull();
                                                return;
                                            }
                                            const ApkMeta meta = parseApkMeta(manifest, arsc, QByteArray(), QString());
                                            AppInfo info = fallbackInfo(pkg);
                                            if (meta.parsed) {
                                                info.parsed = true;
                                                if (!meta.label.isEmpty()) info.label = meta.label;
                                                if (!meta.version.isEmpty()) info.version = meta.version;
                                                info.iconPaths = meta.iconPaths;
                                            }
                                            info.iconLoaded = !info.icon.isNull();
                                            finish(info);
                                        });
                    });
}

void ApkManagerWindow::adbExtractAsync(const QString &apkPath, const QString &entry,
                                       const std::function<void(bool, const QByteArray &)> &done)
{
    const auto quote = [](const QString &s) {
        return QStringLiteral("'") + QString(s).replace(QLatin1Char('\''), QStringLiteral("'\\''")) + QStringLiteral("'");
    };
    const QString cmd = QStringLiteral("unzip -p %1 %2 | base64").arg(quote(apkPath), quote(entry));
    adbAsync(QStringList() << QStringLiteral("shell") << cmd,
             30000,
             [done](bool ok, bool timedOut, const QString &out) {
                 if (!done) return;
                 if (!ok || timedOut) {
                     done(false, QByteArray());
                     return;
                 }
                 done(true, QByteArray::fromBase64(out.toLatin1()));
             });
}

void ApkManagerWindow::adbAsync(const QStringList &args, int timeoutMs,
                                const std::function<void(bool, bool, const QString &)> &done)
{
    // 父对象设为 nullptr：窗口关闭/析构时不会连带 delete 正在运行的 QProcess，
    // 避免 QProcess::finished 回调在对象析构过程中被触发导致崩溃。
    // 窗口关闭后 done 回调由 *m_alive 挡住，不会访问已释放的窗口。
    auto *adb = new qsc::AdbProcess(nullptr);
    const auto alive = m_alive;
    adb->executeWithTimeout(m_serial, args, timeoutMs,
                            [adb, done, alive](bool ok, bool timedOut, const QString &out) {
                                // 窗口已关闭时，回调仍可能从事件循环里送达；此时不能再
                                // 触碰窗口成员（表格/缓存），否则堆损坏导致整个程序崩溃。
                                if (*alive && done) {
                                    done(ok, timedOut, out);
                                }
                                adb->deleteLater();
                            });
}

void ApkManagerWindow::onRefreshClicked()
{
    if (m_loading) {
        return;
    }
    // 快路径：缓存完整说明表格当前内容已全部来自缓存。刷新点击瞬时返回，
    // 不发 adb、不清空、不重建 widget；只在后台静默校验到包集合变化时才重载。
    if (cacheComplete()) {
        // 行数与缓存不一致属于异常残留：瞬时重建一次，页面布局保持完全一致
        if (m_table->rowCount() != m_cachedPkgs.size()) {
            rebuildFromCache();
        }
        verifyPackageListForRefresh();
        return;
    }
    // 首次加载或缓存不完整：完整异步加载
    startLoad(false);
}

void ApkManagerWindow::onLoadIconsClicked()
{
    if (m_cachedPkgs.isEmpty()) {
        return;
    }
    if (m_activeIconLoads > 0) {
        return;
    }
    QStringList todo;
    for (const QString &pkg : m_cachedPkgs) {
        if (!m_iconCacheByPkg.contains(pkg)) {
            todo.append(pkg);
        }
    }
    if (todo.isEmpty()) {
        setStatus(tr("所有图标已按包名缓存，无需重新加载"));
        return;
    }

    m_iconQueue.clear();
    m_iconQueued.clear();
    m_iconDone = 0;
    m_iconTotal = todo.size();
    if (m_loadIconsBtn) {
        m_loadIconsBtn->setEnabled(false);
    }
    for (const QString &pkg : todo) {
        auto it = m_cache.constFind(pkg);
        const QStringList paths = (it != m_cache.constEnd()) ? it->iconPaths : QStringList();
        enqueueIconLoad(pkg, m_pkgPaths.value(pkg), paths, m_loadGeneration);
    }
    setStatus(tr("正在加载图标 0 / %1 …（仅首次，之后按包名缓存）").arg(m_iconTotal));
    pumpIconQueue();
}

void ApkManagerWindow::startLoad(bool useCache)
{
    Q_UNUSED(useCache); // 解析结果始终进 m_cache；是否复用由 cacheComplete() 判定
    if (m_loading) {
        return;
    }
    m_loading = true;
    m_refreshBtn->setEnabled(false);
    m_table->setRowCount(0);
    setStatus(tr("正在获取应用列表…"));

    adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("pm")
             << QStringLiteral("list") << QStringLiteral("packages") << QStringLiteral("-3") << QStringLiteral("-f"),
             15000,
             [this](bool ok, bool timedOut, const QString &out) {
                 onPkgListResult(ok, timedOut, out);
             });
}

void ApkManagerWindow::onPkgListResult(bool ok, bool timedOut, const QString &out)
{
    if (!ok || timedOut) {
        m_loading = false;
        m_refreshBtn->setEnabled(true);
        setStatus(tr("获取应用列表失败"));
        return;
    }
    setupRowsForPackages(parsePackageList(out));
}

QStringList ApkManagerWindow::parsePackageList(const QString &out)
{
    return apkParsePkgList(out, &m_pkgPaths);
}

bool ApkManagerWindow::samePackageSet(const QStringList &a, const QStringList &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    return QSet<QString>(a.begin(), a.end()) == QSet<QString>(b.begin(), b.end());
}

bool ApkManagerWindow::cacheComplete() const
{
    if (m_cachedPkgs.isEmpty()) {
        return false;
    }
    for (const QString &pkg : m_cachedPkgs) {
        auto it = m_cache.constFind(pkg);
        if (it == m_cache.constEnd() || !it->parsed) {
            return false;
        }
    }
    return true;
}

void ApkManagerWindow::setupRowsForPackages(const QStringList &pkgs)
{
    if (pkgs.isEmpty()) {
        m_cachedPkgs.clear();
        m_loading = false;
        m_refreshBtn->setEnabled(true);
        setStatus(tr("未找到第三方应用"));
        return;
    }

    // 新一轮加载：递增代号让上一批并发回调失效，避免旧结果覆盖新表格
    ++m_loadGeneration;
    m_activeParses = 0;
    m_metaDone = 0;
    m_metaTotal = pkgs.size();
    // 新一轮开始，旧世代在飞的图标回调会被 generation 挡掉
    m_iconQueue.clear();
    m_iconQueued.clear();
    m_activeIconLoads = 0;
    m_iconDone = 0;
    m_iconTotal = 0;

    // 记录本次展示顺序；缓存完整性以它为准（卸载/新装后会随之更新）
    m_cachedPkgs = pkgs;
    m_pkgQueue = pkgs;

    // 先按包名铺满列表，随后并发补全名称/版本；全部名称到位后再慢慢加载图标
    m_table->setRowCount(pkgs.size());
    int actionsWidth = 0;
    for (int i = 0; i < pkgs.size(); ++i) {
        const QString &pkg = pkgs.at(i);
        auto *nameItem = new QTableWidgetItem(defaultIcon(), pkg);
        nameItem->setData(ROLE_PKG, pkg);
        setItemText(nameItem, pkg);
        m_table->setItem(i, COL_NAME, nameItem);
        auto *pkgItem = new QTableWidgetItem(pkg);
        pkgItem->setData(ROLE_PKG, pkg);
        setItemText(pkgItem, pkg);
        m_table->setItem(i, COL_PKG, pkgItem);
        auto *versionItem = new QTableWidgetItem(QStringLiteral("…"));
        setItemText(versionItem, QStringLiteral("…"));
        m_table->setItem(i, COL_VERSION, versionItem);

        QWidget *actions = buildActionWidget(pkg);
        m_table->setCellWidget(i, COL_ACTIONS, actions);
        actionsWidth = qMax(actionsWidth, actions->property("preferredWidth").toInt());
    }
    if (actionsWidth > 0) {
        m_table->setColumnWidth(COL_ACTIONS, actionsWidth);
    }

    // 磁盘缓存里已有的名称/版本/图标先瞬时回填，后台批量刷新只是校验更新，
    // 二次打开无需等待设备链路，真正秒开。
    for (const QString &pkg : pkgs) {
        auto it = m_cache.constFind(pkg);
        if (it != m_cache.constEnd() && it->parsed) {
            applyToRow(pkg, *it);
        }
    }
    applyCachedIcons();

    m_loading = true;
    m_refreshBtn->setEnabled(false);
    applyFilter();
    fetchAllVersions(m_loadGeneration);
    startPmLabelLoad(m_loadGeneration);
}

void ApkManagerWindow::applyVersion(const QString &pkg, const QString &version)
{
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QTableWidgetItem *item = m_table->item(row, COL_PKG);
        if (item && item->data(ROLE_PKG).toString() == pkg) {
            setItemText(m_table->item(row, COL_VERSION),
                        version.isEmpty() ? QStringLiteral("-") : version);
            return;
        }
    }
}

void ApkManagerWindow::fetchAllVersions(int generation)
{
    // 一次 dumpsys package（约 1 秒 / 1.4MB）拿到所有包版本号，先于逐包图标解析铺满表格。
    // 逐包解析会覆盖为 APK manifest 中更精确的版本；解析失败时用它兜底，绝不留 "-"。
    adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("dumpsys")
             << QStringLiteral("package"),
             20000,
             [this, generation](bool ok, bool timedOut, const QString &out) {
                 if (!ok || timedOut || generation != m_loadGeneration) {
                     return;
                 }
                 static const QRegularExpression pkgRe(QStringLiteral("Package \\[([^\\]]+)\\]"));
                 static const QRegularExpression verRe(QStringLiteral("versionName=([^\\s]+)"));
                 QString current;
                 const QStringList lines = out.split('\n', Qt::SkipEmptyParts);
                 for (const QString &raw : lines) {
                     const QString line = raw.trimmed();
                     auto pm = pkgRe.match(line);
                     if (pm.hasMatch()) {
                         current = pm.captured(1).trimmed();
                         continue;
                     }
                     auto vm = verRe.match(line);
                     if (vm.hasMatch() && !current.isEmpty()) {
                         const QString ver = vm.captured(1).trimmed();
                         // dumpsys 对无 versionName 的包会输出 "null"，不是有效版本号
                         if (ver.isEmpty() || ver == QStringLiteral("null")) {
                             current.clear();
                             continue;
                         }
                         m_versionsFromDumpsys.insert(current, ver);
                         // 已被逐包解析完成的包不再用 dumpsys 覆盖（以 APK manifest 为准）
                         auto it = m_cache.constFind(current);
                         if (it == m_cache.constEnd() || !it->parsed) {
                             applyVersion(current, ver);
                         }
                         current.clear();
                     }
                 }
                 // 只统计当前列表里的应用（第三方应用），dumpsys 全量包含系统包，数量会误导
                 int got = 0;
                 for (const QString &pkg : m_cachedPkgs) {
                     if (m_versionsFromDumpsys.contains(pkg)) ++got;
                 }
                 // 名称快路径可能比 dumpsys 更快完成；此时不要再把最终状态覆盖回“正在加载名称”。
                if (m_loading && m_metaDone < m_metaTotal) {
                    setStatus(tr("已获取 %1 / %2 个应用版本号，正在加载名称…").arg(got).arg(m_cachedPkgs.size()));
                }
             });
}

void ApkManagerWindow::verifyPackageListForRefresh()
{
    if (m_verifying) {
        return;
    }
    m_verifying = true;
    // adb 子进程在 Windows 上要创建（实测约 30~40ms），
    // 推迟到下一事件循环，让刷新点击处理本身真正瞬时返回。
    QTimer::singleShot(0, this, [this]() {
        adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("pm")
                 << QStringLiteral("list") << QStringLiteral("packages") << QStringLiteral("-3") << QStringLiteral("-f"),
                 15000,
                 [this](bool ok, bool timedOut, const QString &out) {
                     onRefreshVerifyResult(ok, timedOut, out);
                 });
    });
}

void ApkManagerWindow::onRefreshVerifyResult(bool ok, bool timedOut, const QString &out)
{
    m_verifying = false;
    if (!ok || timedOut) {
        // 静默失败：保留当前展示，不打断用户操作
        return;
    }
    const QStringList fresh = parsePackageList(out);
    if (fresh.isEmpty()) {
        return;
    }
    if (samePackageSet(fresh, m_cachedPkgs)) {
        // 集合未变：页面已是最新，完全不触碰表格
        return;
    }
    // 集合变化（新装/卸载）：复用本次校验结果重载，不再重复发一次 adb list
    m_loading = true;
    m_refreshBtn->setEnabled(false);
    m_table->setRowCount(0);
    setStatus(tr("正在获取应用列表…"));
    setupRowsForPackages(fresh);
}

void ApkManagerWindow::rebuildFromCache()
{
    m_table->setRowCount(m_cachedPkgs.size());
    int actionsWidth = 0;
    for (int i = 0; i < m_cachedPkgs.size(); ++i) {
        const QString &pkg = m_cachedPkgs.at(i);
        auto it = m_cache.constFind(pkg);
        const AppInfo *info = (it != m_cache.constEnd() && it->parsed) ? &(*it) : nullptr;
        const QString name = info ? info->label : pkg;
        const QPixmap cached = m_iconCacheByPkg.value(pkg);
        const QPixmap icon = !cached.isNull() ? cached
                             : ((info && !info->icon.isNull()) ? info->icon : defaultIcon());

        auto *nameItem = new QTableWidgetItem(icon, name);
        nameItem->setData(ROLE_PKG, pkg);
        setItemText(nameItem, name);
        m_table->setItem(i, COL_NAME, nameItem);

        auto *pkgItem = new QTableWidgetItem(pkg);
        pkgItem->setData(ROLE_PKG, pkg);
        setItemText(pkgItem, pkg);
        m_table->setItem(i, COL_PKG, pkgItem);

        const QString version = info
                                ? (info->version.isEmpty() ? QStringLiteral("-") : info->version)
                                : QStringLiteral("…");
        auto *versionItem = new QTableWidgetItem(version);
        setItemText(versionItem, version);
        m_table->setItem(i, COL_VERSION, versionItem);

        QWidget *actions = buildActionWidget(pkg);
        m_table->setCellWidget(i, COL_ACTIONS, actions);
        actionsWidth = qMax(actionsWidth, actions->property("preferredWidth").toInt());
    }
    if (actionsWidth > 0) {
        m_table->setColumnWidth(COL_ACTIONS, actionsWidth);
    }
    applyFilter();
}

QWidget *ApkManagerWindow::buildActionWidget(const QString &pkg)
{
    auto *widget = new QWidget(m_table);
    auto *layout = new QHBoxLayout(widget);
    layout->setContentsMargins(4, 2, 4, 2);
    layout->setSpacing(4);

    struct ActionDef
    {
        QString text;
        void (ApkManagerWindow::*slot)();
    };
    const ActionDef defs[] = {
        { tr("打开"), &ApkManagerWindow::onOpenClicked },
        { tr("卸载"), &ApkManagerWindow::onUninstallClicked },
        { tr("清缓存"), &ApkManagerWindow::onClearCacheClicked },
        { tr("杀进程"), &ApkManagerWindow::onForceStopClicked },
    };

    // 关键：全局 qss 给 QPushButton 设了 padding: 0 16px（左右共 32px），
    // 若用 horizontalAdvance + 固定余量算宽度会漏算 padding，导致“清缓存/杀进程”文字被裁。
    // 正确做法是先创建真实按钮、用其 sizeHint() —— Qt 会按当前 style + qss padding + 字体
    // 自动算出恰好容纳文字的宽度，再统一取最大值，保证任何 DPI/语言下文字都完整显示。
    QList<QPushButton *> buttons;
    for (const ActionDef &def : defs) {
        auto *btn = new QPushButton(def.text, widget);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setProperty("pkg", pkg);
        connect(btn, &QPushButton::clicked, this, def.slot);
        layout->addWidget(btn);
        buttons.append(btn);
    }
    int btnW = 0;
    const QFontMetrics fm(buttons.isEmpty() ? widget->font() : buttons.first()->font());
    for (int i = 0; i < buttons.size(); ++i) {
        // sizeHint 已含 qss padding；另取 fontMetrics 文字宽 + 40px 作为下限
        // （40 = 左右各 16px qss padding + 8px 余量），双保险防止任何环境下裁字。
        const int textFloor = fm.horizontalAdvance(defs[i].text) + 40;
        btnW = qMax(btnW, qMax(buttons.at(i)->sizeHint().width(), textFloor));
    }
    // 统一样式：等宽 + 固定高度，避免布局挤压；+2px 兜底 focus 边框等差异
    const int finalBtnW = btnW + 2;
    for (QPushButton *btn : buttons) {
        btn->setFixedWidth(finalBtnW);
    }
    // 显式算出操作区总宽度（4 按钮 + 3 间距 + 左右 margin），存为属性供列宽使用。
    // 不依赖 QWidget::sizeHint()，避免 setFixedWidth 后 hint 未刷新导致列宽偏小再次裁字。
    const int totalW = buttons.size() * finalBtnW
                       + (buttons.size() - 1) * layout->spacing()
                       + layout->contentsMargins().left() + layout->contentsMargins().right();
    widget->setProperty("preferredWidth", totalW);
    return widget;
}

QString ApkManagerWindow::currentPkgFromSender() const
{
    auto *btn = qobject_cast<QPushButton *>(sender());
    if (!btn) {
        return QString();
    }
    return btn->property("pkg").toString();
}

void ApkManagerWindow::startPmLabelLoad(int generation)
{
    // 名称快路径：把内置 DEX 推到设备，用 app_process 调 PackageManager.loadLabel，
    // 一次拿到全部第三方包 label（实测无线 adb 约 1.6s），不再拉取 resources.arsc。
    // 失败或漏包时才退回原来的批量拆包链路，保证功能不中断。
    const auto fallback = [this, generation]() {
        if (generation == m_loadGeneration) {
            m_metaDone = 0;
            startBulkMetaLoad(generation);
        }
    };

    setStatus(tr("正在批量获取应用名称…"));

    QFile dexFile(QStringLiteral(":/pmnames.dex"));
    if (!dexFile.open(QIODevice::ReadOnly)) {
        fallback();
        return;
    }
    const QByteArray dex = dexFile.readAll();
    dexFile.close();
    if (!dex.startsWith("dex\n") && !dex.startsWith("dey\n")) {
        fallback();
        return;
    }

    const QString localDex = QDir::tempPath() + QStringLiteral("/qtscrcpy_pmnames_")
                             + QString::number(QCoreApplication::applicationPid()) + QStringLiteral("_")
                             + QString::number(generation) + QStringLiteral(".dex");
    {
        QFile out(localDex);
        if (!out.open(QIODevice::WriteOnly) || out.write(dex) != dex.size()) {
            fallback();
            return;
        }
    }

    const QStringList remoteCandidates = QStringList()
        << QStringLiteral("/sdcard/qtscrcpy_pmnames.dex")
        << QStringLiteral("/data/local/tmp/qtscrcpy_pmnames.dex");

    auto tryPush = std::make_shared<std::function<void(int)>>();
    *tryPush = [this, generation, localDex, remoteCandidates, fallback, tryPush](int index) {
        if (generation != m_loadGeneration) {
            QFile::remove(localDex);
            return;
        }
        if (index >= remoteCandidates.size()) {
            QFile::remove(localDex);
            fallback();
            return;
        }

        const QString remoteDex = remoteCandidates.at(index);
        adbAsync(QStringList() << QStringLiteral("push") << localDex << remoteDex, 15000,
                 [this, generation, localDex, remoteDex, fallback, tryPush, index](bool ok, bool timedOut, const QString &) {
                     QFile::remove(localDex);
                     if (generation != m_loadGeneration) {
                         return;
                     }
                     if (!ok || timedOut) {
                         (*tryPush)(index + 1);
                         return;
                     }

                     adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("app_process")
                              << QStringLiteral("-Djava.class.path=%1").arg(remoteDex)
                              << QStringLiteral("/system/bin") << QStringLiteral("applist.Main"),
                              12000,
                              [this, generation, remoteDex, fallback, tryPush, index](bool appOk, bool appTimedOut, const QString &out) {
                                  if (generation != m_loadGeneration) {
                                      return;
                                  }
                                  adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("rm")
                                           << QStringLiteral("-f") << remoteDex,
                                           10000, [](bool, bool, const QString &) {});
                                  if (!appOk || appTimedOut) {
                                      (*tryPush)(index + 1);
                                      return;
                                  }

                                  QHash<QString, QString> labels;
                                  const QSet<QString> wanted(m_cachedPkgs.begin(), m_cachedPkgs.end());
                                  for (const QString &raw : out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
                                      const QString line = raw.trimmed();
                                      const QStringList fields = line.split(QLatin1Char('\t'), Qt::KeepEmptyParts);
                                      if (fields.size() < 3) {
                                          continue;
                                      }
                                      const QString pkg = fields.at(0).trimmed();
                                      if (!wanted.contains(pkg)) {
                                          continue;
                                      }
                                      const QByteArray decoded = QByteArray::fromBase64(fields.at(2).trimmed().toLatin1());
                                      const QString label = QString::fromUtf8(decoded).trimmed();
                                      if (!label.isEmpty()) {
                                          labels.insert(pkg, label);
                                      }
                                  }
                                  if (labels.isEmpty()) {
                                      fallback();
                                      return;
                                  }

                                  int done = 0;
                                  for (const QString &pkg : m_cachedPkgs) {
                                      auto it = labels.constFind(pkg);
                                      if (it == labels.constEnd()) {
                                          continue;
                                      }
                                      AppInfo info = m_cache.value(pkg, fallbackInfo(pkg));
                                      info.label = it.value();
                                      info.parsed = true;
                                      if (info.version.isEmpty()) {
                                          const auto ver = m_versionsFromDumpsys.constFind(pkg);
                                          if (ver != m_versionsFromDumpsys.constEnd()) {
                                              info.version = ver.value();
                                          }
                                      }
                                      m_cache.insert(pkg, info);
                                      applyToRow(pkg, info);
                                      ++done;
                                  }
                                  m_metaDone = done;
                                  setStatus(tr("已通过 PackageManager 加载 %1 / %2 个应用名称…")
                                                .arg(done).arg(m_cachedPkgs.size()));
                                  if (done == m_cachedPkgs.size()) {
                                      applyCachedIcons();
                                      finishMetaStage(generation);
                                  } else {
                                      m_metaDone = 0;
                                      startBulkMetaLoad(generation);
                                  }
                              });
                     });
    };
    (*tryPush)(0);
}

void ApkManagerWindow::startBulkMetaLoad(int generation)
{
    // 逐包 unzip 实测 12 秒只能完成 4 个包，改成设备端一次性拆包 + gzip -1 + 单次 pull。
    // 设备端约 6 秒、拉回约 7 秒，解析全在本地完成，名称/版本号秒级铺满。
    const QString tag = QString::number(QCoreApplication::applicationPid());
    const QString remoteDir = QStringLiteral("/sdcard/qtscrcpy_apkmeta_") + tag;
    const QString remoteTar = remoteDir + QStringLiteral(".tar.gz");
    const QString localTar = QDir(m_localApkDir).absoluteFilePath(QStringLiteral("apkmeta.tar.gz"));
    QFile::remove(localTar);
    setStatus(tr("正在批量获取应用名称…"));

    const QString script =
        QStringLiteral("DIR=%1\nOUT=%2\nrm -rf \"$DIR\" \"$OUT\"\nmkdir -p \"$DIR\" || exit 1\n")
            .arg(remoteDir, remoteTar)
        + QStringLiteral("pm list packages -3 -f | while IFS= read -r line; do\n")
        + QStringLiteral("  body=${line#package:}\n  apk=${body%=*}\n  pkg=${body##*=}\n")
        + QStringLiteral("  [ -z \"$apk\" ] && continue\n")
        + QStringLiteral("  unzip -p \"$apk\" AndroidManifest.xml > \"$DIR/$pkg.manifest\" 2>/dev/null\n")
        + QStringLiteral("  unzip -p \"$apk\" resources.arsc > \"$DIR/$pkg.arsc\" 2>/dev/null\n")
        + QStringLiteral("done\n")
        + QStringLiteral("tar -cf - -C \"$DIR\" . | gzip -1 > \"$OUT\"\nrm -rf \"$DIR\"\ntest -s \"$OUT\" && echo OK\n");

    const auto fallback = [this, generation]() {
        if (generation == m_loadGeneration) {
            pumpParseQueue(); // 批量链路失败时退回逐包解析，保证功能不中断
        }
    };

    adbAsync(QStringList() << QStringLiteral("shell") << script, 90000,
             [this, generation, remoteTar, localTar, fallback](bool ok, bool timedOut, const QString &) {
                 if (!ok || timedOut || generation != m_loadGeneration) {
                     fallback();
                     return;
                 }
                 adbAsync(QStringList() << QStringLiteral("pull") << remoteTar << localTar, 180000,
                          [this, generation, remoteTar, localTar, fallback](bool pullOk, bool pullTimedOut, const QString &) {
                              if (!pullOk || pullTimedOut || generation != m_loadGeneration) {
                                  fallback();
                                  return;
                              }
                              adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("rm -rf") << remoteTar,
                                       10000, [](bool, bool, const QString &) {});

                              QFile file(localTar);
                              QByteArray tar;
                              if (file.open(QIODevice::ReadOnly)) {
                                  const QByteArray gz = file.readAll();
                                  file.close();
                                  inflateGzipPayload(gz, &tar);
                              }
                              QFile::remove(localTar);
                              QMap<QString, QByteArray> files;
                              parseTarEntries(tar, files);
                              if (files.isEmpty() || generation != m_loadGeneration) {
                                  fallback();
                                  return;
                              }

                              for (const QString &pkg : m_cachedPkgs) {
                                  const QByteArray manifest = files.value(pkg + QStringLiteral(".manifest"));
                                  const QByteArray arsc = files.value(pkg + QStringLiteral(".arsc"));
                                  const ApkMeta meta = parseApkMeta(manifest, arsc, QByteArray(), QString());
                                  AppInfo info = fallbackInfo(pkg);
                                  if (meta.parsed) {
                                      info.parsed = true;
                                      if (!meta.label.isEmpty()) info.label = meta.label;
                                      if (!meta.version.isEmpty()) info.version = meta.version;
                                      info.iconPaths = meta.iconPaths;
                                  }
                                  if (!info.parsed) {
                                      const auto ver = m_versionsFromDumpsys.constFind(pkg);
                                      if (ver != m_versionsFromDumpsys.constEnd() && info.version.isEmpty()) {
                                          info.version = ver.value();
                                      }
                                      info.parsed = true;
                                  }
                                  m_cache.insert(pkg, info);
                                  applyToRow(pkg, info);
                                  ++m_metaDone;
                              }
                              applyCachedIcons();
                              finishMetaStage(generation);
                          });
             });
}

void ApkManagerWindow::finishMetaStage(int generation)
{
    if (generation != m_loadGeneration) {
        return;
    }
    saveDiskCache();
    m_loading = false;
    m_refreshBtn->setEnabled(true);
    const int cachedIcons = m_iconCacheByPkg.size();
    setStatus(tr("已加载 %1 个应用名称；已缓存图标 %2 个，点击「加载图标」补全其余")
                  .arg(m_metaDone).arg(cachedIcons));
}

void ApkManagerWindow::pumpParseQueue()
{
    // 阶段一：缓存命中的行瞬时填充；未命中的包并发解析 manifest/arsc 取名称/版本。
    // 图标永不自动拉取，只在用户点「加载图标」时启动。
    while (m_activeParses < MAX_CONCURRENT_PARSES && !m_pkgQueue.isEmpty()) {
        const QString pkg = m_pkgQueue.takeFirst();

        auto it = m_cache.constFind(pkg);
        if (it != m_cache.constEnd() && it->parsed) {
            applyToRow(pkg, *it);
            ++m_metaDone;
            continue;
        }

        ++m_activeParses;
        startParseOne(pkg, m_loadGeneration);
    }

    if (m_activeParses == 0 && m_pkgQueue.isEmpty()) {
        finishMetaStage(m_loadGeneration);
    } else if (m_metaTotal > 0) {
        setStatus(tr("正在加载应用名称 %1 / %2 …").arg(m_metaDone).arg(m_metaTotal));
    }
}

void ApkManagerWindow::onParseOneFinished()
{
    if (m_activeParses > 0) {
        --m_activeParses;
    }
    ++m_metaDone;
    pumpParseQueue();
}

void ApkManagerWindow::enqueueIconLoad(const QString &pkg, const QString &devicePath,
                                       const QStringList &iconPaths, int generation)
{
    if (generation != m_loadGeneration || pkg.isEmpty() || m_iconQueued.contains(pkg)) {
        return;
    }
    auto it = m_cache.constFind(pkg);
    // iconLoaded 只表示“尝试过”；名称快路径下的老缓存可能尝试失败但没有图标。
    // 只要没有真实图标可展示，点击按钮就应重试，而不是把任务当成已完成。
    if (it != m_cache.constEnd() && it->iconLoaded && m_iconCacheByPkg.contains(pkg)) {
        return;
    }
    IconTask task;
    task.pkg = pkg;
    task.devicePath = devicePath.isEmpty() ? m_pkgPaths.value(pkg) : devicePath;
    task.paths = iconPaths;
    m_iconQueue.append(task);
    m_iconQueued.insert(pkg);
    ++m_iconTotal;
}

void ApkManagerWindow::pumpIconQueue()
{
    // 只在用户点击「加载图标」后才会走到这里；4 并发慢加载，不干扰名称/版本号。
    while (m_activeIconLoads < MAX_CONCURRENT_ICON_LOADS && !m_iconQueue.isEmpty()) {
        const IconTask task = m_iconQueue.takeFirst();
        ++m_activeIconLoads;
        startIconLoad(task.pkg, task.devicePath, task.paths, m_loadGeneration);
    }
    if (m_activeIconLoads == 0 && m_iconQueue.isEmpty()) {
        saveGlobalIconCache();
        if (m_loadIconsBtn) {
            m_loadIconsBtn->setEnabled(true);
        }
        setStatus(tr("图标加载完成：%1 / %2 已按包名缓存").arg(m_iconDone).arg(m_iconTotal));
    }
}

void ApkManagerWindow::startIconLoad(const QString &pkg, const QString &devicePath,
                                     const QStringList &iconPaths, int generation, bool allowMetaLookup)
{
    const auto finish = [this, pkg, generation](const QPixmap &icon) {
        if (generation != m_loadGeneration) {
            return;
        }
        auto it = m_cache.find(pkg);
        if (it != m_cache.end()) {
            it->iconLoaded = true;
            if (!icon.isNull()) {
                it->icon = icon;
            }
        }
        if (!icon.isNull()) {
            m_iconCacheByPkg.insert(pkg, icon); // 按包名长期缓存，换设备/换 serial 也复用
            saveGlobalIconCache();
            applyIconToRow(pkg, icon);
        }
        ++m_iconDone;
        m_iconQueued.remove(pkg);
        setStatus(tr("正在加载图标 %1 / %2 …（仅首次，之后按包名缓存）")
                      .arg(m_iconDone).arg(m_iconTotal));
        onIconLoadFinished(generation);
    };

    if (iconPaths.isEmpty()) {
        // 老缓存没有 iconPaths：仅在本次点击里临时取一次 manifest/arsc 得到路径，不会自动重复。
        if (allowMetaLookup && !devicePath.isEmpty()) {
            adbExtractAsync(devicePath, QStringLiteral("AndroidManifest.xml"),
                            [this, pkg, devicePath, generation, finish](bool ok, const QByteArray &manifest) {
                                if (generation != m_loadGeneration) return;
                                if (!ok || manifest.isEmpty()) {
                                    finish(QPixmap());
                                    return;
                                }
                                adbExtractAsync(devicePath, QStringLiteral("resources.arsc"),
                                                [this, pkg, devicePath, manifest, generation, finish]
                                                (bool arscOk, const QByteArray &arsc) {
                                                    if (generation != m_loadGeneration) return;
                                                    if (!arscOk) {
                                                        finish(QPixmap());
                                                        return;
                                                    }
                                                    const ApkMeta meta =
                                                        parseApkMeta(manifest, arsc, QByteArray(), QString());
                                                    startIconLoad(pkg, devicePath, meta.iconPaths, generation, false);
                                                });
                            });
            return;
        }
        finish(QPixmap());
        return;
    }

    std::function<void(int)> tryNext;
    tryNext = [this, devicePath, iconPaths, generation, finish, &tryNext](int index) {
        if (generation != m_loadGeneration) {
            return;
        }
        if (index >= iconPaths.size()) {
            finish(QPixmap());
            return;
        }
        adbExtractAsync(devicePath, iconPaths.at(index),
                        [this, iconPaths, generation, finish, &tryNext, index](bool ok, const QByteArray &bytes) {
                            if (generation != m_loadGeneration) {
                                return;
                            }
                            QImage img;
                            if (ok && !bytes.isEmpty() && img.loadFromData(bytes) && !img.isNull()) {
                                finish(QPixmap::fromImage(img));
                            } else {
                                tryNext(index + 1); // 换个密度/配置候选再试
                            }
                        });
    };
    tryNext(0);
}

void ApkManagerWindow::onIconLoadFinished(int generation)
{
    if (generation != m_loadGeneration) {
        return;
    }
    if (m_activeIconLoads > 0) {
        --m_activeIconLoads;
    }
    pumpIconQueue();
}

void ApkManagerWindow::startParseOne(const QString &pkg, int generation)
{
    // 阶段一完成：名称/版本立刻进表格，图标只入队，不阻塞后续包的名称解析。
    const auto doParse = [this, pkg, generation](const QString &devicePath) {
        parseMetaFromDeviceApk(pkg, devicePath, generation,
                               [this, pkg, generation, devicePath](AppInfo info) {
                                   if (generation != m_loadGeneration) return;
                                   if (!info.parsed) {
                                       // 解析失败：直接用已预取的全量版本号，无需再逐包 dumpsys
                                       const auto ver = m_versionsFromDumpsys.constFind(pkg);
                                       if (ver != m_versionsFromDumpsys.constEnd() && info.version.isEmpty()) {
                                           info.version = ver.value();
                                       }
                                       info.parsed = true;
                                   }
                                   m_cache.insert(pkg, info);
                                   applyToRow(pkg, info);
                                   onParseOneFinished();
                               });
    };

    // 大优化：pm list packages -3 -f 已一次性给出 APK 路径，省掉每包一次 pm path
    const QString knownPath = m_pkgPaths.value(pkg);
    if (!knownPath.isEmpty()) {
        doParse(knownPath);
        return;
    }

    // 老设备/命令不支持 -f 时的兜底
    adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("pm")
             << QStringLiteral("path") << pkg,
             15000,
             [this, pkg, generation, doParse](bool ok, bool timedOut, const QString &out) {
                 if (generation != m_loadGeneration) {
                     return;
                 }
                 QString devicePath;
                 for (const QString &raw : out.split('\n', Qt::SkipEmptyParts)) {
                     const QString line = raw.trimmed();
                     if (line.startsWith(QStringLiteral("package:"))) {
                         devicePath = line.mid(QStringLiteral("package:").size()).trimmed();
                         break;
                     }
                 }
                 if (!ok || timedOut || devicePath.isEmpty()) {
                     qWarning() << "apk manager: pm path failed for" << pkg
                                << "ok=" << ok << "timeout=" << timedOut;
                     adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("dumpsys")
                              << QStringLiteral("package") << pkg,
                              15000,
                              [this, pkg, generation](bool dOk, bool dTimeout, const QString &out) {
                                  if (generation != m_loadGeneration) return;
                                  AppInfo info = fallbackInfo(pkg);
                                  if (dOk && !dTimeout) {
                                      QRegularExpression re(QStringLiteral("versionName[=: ]+([^\\s]+)"));
                                      auto m = re.match(out);
                                      if (m.hasMatch()) info.version = m.captured(1);
                                      info.parsed = true;
                                  }
                                  // 连 APK 路径都拿不到，图标阶段无从下手，直接标记完成
                                  info.iconLoaded = true;
                                  m_cache.insert(pkg, info);
                                  applyToRow(pkg, info);
                                  onParseOneFinished();
                              });
                     return;
                 }
                 doParse(devicePath);
             });
}

ApkManagerWindow::AppInfo ApkManagerWindow::parseApk(const QString &pkg, const QString &localApk)
{
    return apkParseFile(pkg, localApk);
}

ApkManagerWindow::AppInfo ApkManagerWindow::fallbackInfo(const QString &pkg) const
{
    return apkFallbackInfo(pkg);
}

QString ApkManagerWindow::cacheFilePath() const
{
    return apkCacheFilePath(m_serial);
}

void ApkManagerWindow::loadDiskCache()
{
    readDiskCache(m_serial, m_cache);
}

void ApkManagerWindow::saveDiskCache() const
{
    writeDiskCache(m_serial, m_cache);
}

void ApkManagerWindow::loadGlobalIconCache()
{
    readGlobalIconCache(m_iconCacheByPkg);
}

void ApkManagerWindow::saveGlobalIconCache() const
{
    writeGlobalIconCache(m_iconCacheByPkg);
}

void ApkManagerWindow::applyCachedIcons()
{
    for (auto it = m_iconCacheByPkg.constBegin(); it != m_iconCacheByPkg.constEnd(); ++it) {
        applyIconToRow(it.key(), it.value());
    }
}

void ApkManagerWindow::applyToRow(const QString &pkg, const AppInfo &info)
{
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QTableWidgetItem *item = m_table->item(row, COL_PKG);
        if (item && item->data(ROLE_PKG).toString() == pkg) {
            auto *nameItem = m_table->item(row, COL_NAME);
            if (nameItem) {
                setItemText(nameItem, info.label);
            }
            applyIconToRow(pkg, info.icon);
            setItemText(m_table->item(row, COL_VERSION),
                        info.version.isEmpty() ? QStringLiteral("-") : info.version);
            if (m_filterEdit && !m_filterEdit->text().trimmed().isEmpty()) {
                applyFilter();
            }
            return;
        }
    }
}

void ApkManagerWindow::applyIconToRow(const QString &pkg, const QPixmap &icon)
{
    if (icon.isNull()) {
        return; // 名称阶段还没有图标：保留表格里的默认图标，等阶段二补上
    }
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QTableWidgetItem *item = m_table->item(row, COL_PKG);
        if (item && item->data(ROLE_PKG).toString() == pkg) {
            if (auto *nameItem = m_table->item(row, COL_NAME)) {
                nameItem->setIcon(QIcon(icon));
            }
            return;
        }
    }
}

void ApkManagerWindow::openApp(const QString &pkg)
{
    adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("monkey")
             << QStringLiteral("-p") << pkg << QStringLiteral("1"),
             15000,
             [this, pkg](bool ok, bool timedOut, const QString &out) {
                 // monkey 在部分 ROM 上“启动失败”仍返回退出码 0，必须看输出文本判定。
                 const bool launched = ok && !timedOut
                                      && out.contains(QStringLiteral("Events injected"), Qt::CaseInsensitive);
                 if (launched) {
                     setStatus(tr("已打开 %1").arg(pkg));
                 } else {
                     // 附带失败原因，便于识别“无可启动 Activity”等情况
                     QString reason;
                     if (out.contains(QStringLiteral("No activities found"), Qt::CaseInsensitive)) {
                         reason = tr("应用没有可启动的界面");
                     }
                     setStatus(tr("打开失败：%1").arg(pkg) + (reason.isEmpty() ? QString() : QStringLiteral("（") + reason + QStringLiteral("）")));
                 }
             });
}

void ApkManagerWindow::uninstallApp(const QString &pkg)
{
    adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("pm")
             << QStringLiteral("uninstall") << pkg,
             20000,
             [this, pkg](bool ok, bool timedOut, const QString &out) {
                 const bool success = ok && !timedOut && out.contains(QStringLiteral("Success"), Qt::CaseInsensitive);
                 setStatus(success ? tr("已卸载 %1").arg(pkg) : tr("卸载失败：%1").arg(pkg));
                 if (success) {
                    m_cache.remove(pkg);
                    m_cachedPkgs.removeAll(pkg);
                    m_iconCacheByPkg.remove(pkg); // 卸载后不再复用旧图标
                    saveDiskCache();
                    saveGlobalIconCache();
                    startLoad(true);
                 }
             });
}

void ApkManagerWindow::clearAppCache(const QString &pkg)
{
    adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("pm")
             << QStringLiteral("clear") << pkg,
             15000,
             [this, pkg](bool ok, bool timedOut, const QString &out) {
                 const bool success = ok && !timedOut && out.contains(QStringLiteral("Success"), Qt::CaseInsensitive);
                 setStatus(success ? tr("已清除 %1 的缓存").arg(pkg) : tr("清缓存失败：%1").arg(pkg));
             });
}

void ApkManagerWindow::forceStopApp(const QString &pkg)
{
    adbAsync(QStringList() << QStringLiteral("shell") << QStringLiteral("am")
             << QStringLiteral("force-stop") << pkg,
             15000,
             [this, pkg](bool ok, bool timedOut, const QString &out) {
                 setStatus((ok && !timedOut) ? tr("已杀掉 %1 的进程").arg(pkg) : tr("杀进程失败：%1").arg(pkg));
                 Q_UNUSED(out);
             });
}

void ApkManagerWindow::onOpenClicked()
{
    const QString pkg = currentPkgFromSender();
    if (!pkg.isEmpty()) openApp(pkg);
}

void ApkManagerWindow::onUninstallClicked()
{
    const QString pkg = currentPkgFromSender();
    if (pkg.isEmpty()) return;
    if (QMessageBox::question(this, tr("卸载确认"), tr("确定卸载 %1 吗？").arg(pkg),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes) {
        uninstallApp(pkg);
    }
}

void ApkManagerWindow::onClearCacheClicked()
{
    const QString pkg = currentPkgFromSender();
    if (!pkg.isEmpty()) clearAppCache(pkg);
}

void ApkManagerWindow::onForceStopClicked()
{
    const QString pkg = currentPkgFromSender();
    if (!pkg.isEmpty()) forceStopApp(pkg);
}

QPixmap ApkManagerWindow::defaultIcon()
{
    return apkDefaultIcon();
}
