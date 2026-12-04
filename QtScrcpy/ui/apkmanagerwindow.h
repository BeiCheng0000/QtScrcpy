#ifndef APKMANAGERWINDOW_H
#define APKMANAGERWINDOW_H

#include <QHash>
#include <QMap>
#include <QPixmap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QWidget>

#include <functional>
#include <memory>

class QCloseEvent;
class QLabel;
class QLineEdit;
class QPushButton;
class QTableWidget;
class QTableWidgetItem;
class QMenu;

namespace qsc
{
    class AdbProcess;
}

/// 单个应用的解析结果（供 APK 管理窗口与连接时的后台预热共享同一磁盘缓存格式）
struct ApkAppInfo
{
    QString label;
    QString version;
    QPixmap icon;
    QStringList iconPaths; // 图标候选路径，名称阶段拿到后留给图标阶段用
    bool parsed = false;    // 名称/版本是否已解析完成（区分“解析失败”与“尚未解析”）
    bool iconLoaded = false; // 图标是否已尝试加载完成（含确实无图标的情况）
};

/// 单设备 APK 管理窗口：列出第三方应用（图标/名称/包名/版本号），支持打开/卸载/清缓存/杀进程。
/// 应用名称、图标与版本号由 Qt 内部解析 APK 得到，不依赖主机 aapt/tar；失败时降级为包名 + 占位图标，版本号走 dumpsys。
class ApkManagerWindow : public QWidget
{
    Q_OBJECT
public:
    explicit ApkManagerWindow(const QString &serial, QWidget *parent = nullptr);
    ~ApkManagerWindow() override;

    // 设备连接时后台预热缓存：异步解析该设备第三方应用并写入磁盘，
    // 使之后打开 APK 管理窗口直接命中缓存、秒开。无 UI、不阻塞连接流程。
    static void warmUpCache(const QString &serial);
    static void clearWarmedCache(const QString &serial); // 设备断开时清除，重连可再预热

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override; // 表格 Ctrl+C 复制

private slots:
    void onRefreshClicked();
    void onLoadIconsClicked();                     // 手动首次加载图标，之后走包名缓存
    void onFilterTextChanged(const QString &text); // 包名/名称模糊筛选
    void onTableContextMenu(const QPoint &pos); // 表格右键菜单（复制文本）
    void onPkgListResult(bool ok, bool timedOut, const QString &out);
    void onRefreshVerifyResult(bool ok, bool timedOut, const QString &out); // 刷新后台静默校验回调
    void onOpenClicked();
    void onUninstallClicked();
    void onClearCacheClicked();
    void onForceStopClicked();

private:
    using AppInfo = ApkAppInfo; // 与磁盘缓存/预热 worker 共用同一结构

    struct IconTask
    {
        QString pkg;
        QString devicePath;
        QStringList paths;
    };

    void buildUi();
    void retranslateUi();
    void startLoad(bool useCache);
    void applyToRow(const QString &pkg, const AppInfo &info);
    void applyIconToRow(const QString &pkg, const QPixmap &icon);
    void applyCachedIcons();                                     // 用全局包名缓存覆盖默认图标
    void setStatus(const QString &text);
    void applyFilter(); // 按关键字隐藏不匹配的行

    // 刷新快路径：内存缓存完整时直接复用，避免重复 adb / pull
    bool cacheComplete() const;                                  // 所有包都已解析完成
    void verifyPackageListForRefresh();                          // 后台静默校验包集合
    void setupRowsForPackages(const QStringList &pkgs);          // 用已知包名铺行并启动并发解析
    void rebuildFromCache();                                     // 兜底：用缓存瞬时重建表格
    QStringList parsePackageList(const QString &out);     // 从 pm list 输出提取并去重包名
    static bool samePackageSet(const QStringList &a, const QStringList &b);

    // 首次加载：并发解析 + 磁盘缓存（窗口重开/程序重启仍可秒开）
    void loadDiskCache();                                        // 启动时载入磁盘缓存
    void loadGlobalIconCache();                                  // 按包名长期缓存的图标
    void saveGlobalIconCache() const;
    void saveDiskCache() const;                                  // 解析完成后整体原子写回
    QString cacheFilePath() const;                               // 按 serial 隔离的缓存文件
    void fetchAllVersions(int generation);                     // 一次 dumpsys package 全量取版本号，先铺满表格
    void applyVersion(const QString &pkg, const QString &version); // 只更新版本列
    void startPmLabelLoad(int generation);                       // 名称快路径：设备端 PackageManager 一次性批量取 label
    void startBulkMetaLoad(int generation);                      // 快路径失败时的兜底：设备端批量拆包 + 单次拉取
    void finishMetaStage(int generation);                        // 名称阶段收尾，随后启动图标队列
    void pumpParseQueue();                                       // 批量失败时的逐包兜底
    void startParseOne(const QString &pkg, int generation);      // 单个包只取 manifest/arsc，不取图标
    void onParseOneFinished();                                   // 名称任务完成，继续调度
    void enqueueIconLoad(const QString &pkg, const QString &devicePath,
                         const QStringList &iconPaths, int generation); // 阶段二：名称全齐后再排队取图标
    void pumpIconQueue();
    void startIconLoad(const QString &pkg, const QString &devicePath,
                       const QStringList &iconPaths, int generation, bool allowMetaLookup = true);
    void onIconLoadFinished(int generation);
    AppInfo parseApk(const QString &pkg, const QString &localApk);
    AppInfo fallbackInfo(const QString &pkg) const;

    // 设置单元格文本并同步悬浮提示（超长文本鼠标悬浮显示全文）
    static void setItemText(QTableWidgetItem *item, const QString &text);
    void copyText(const QString &text); // 复制到剪贴板并在状态栏提示

    QWidget *buildActionWidget(const QString &pkg);
    QString currentPkgFromSender() const;

    // 对当前设备执行一次 adb 命令，结果回调 done(ok, timedOut, out)
    // 设备端 unzip 提取 APK 内单个文件（base64 回传，避免拉取几十 MB 的整包）
    // 阶段一：只解析 AndroidManifest.xml + resources.arsc，得到名称/版本和图标路径；
    // 图标数据不在这一阶段取，保证所有名称先铺满表格。
    void parseMetaFromDeviceApk(const QString &pkg, const QString &devicePath, int generation,
                                const std::function<void(const AppInfo &)> &done);
    void adbExtractAsync(const QString &apkPath, const QString &entry,
                         const std::function<void(bool, const QByteArray &)> &done);
    void adbAsync(const QStringList &args, int timeoutMs,
                  const std::function<void(bool, bool, const QString &)> &done);

    // 操作按钮
    void openApp(const QString &pkg);
    void uninstallApp(const QString &pkg);
    void clearAppCache(const QString &pkg);
    void forceStopApp(const QString &pkg);

    static QPixmap defaultIcon();

    QString m_serial;
    QTableWidget *m_table = nullptr;
    QPushButton *m_loadIconsBtn = nullptr;
    QPushButton *m_refreshBtn = nullptr;
    QLineEdit *m_filterEdit = nullptr;
    QLabel *m_statusLabel = nullptr;

    QHash<QString, QString> m_versionsFromDumpsys; // 全量版本号（解析失败时兜底）
    QHash<QString, QString> m_pkgPaths; // pm list -f 一次性拿到的包名 -> APK 路径，省去每包一次 pm path
    QStringList m_pkgQueue;   // 待解析包队列（顺序与表格行一致）
    QString m_localApkDir;    // 本地临时目录
    bool m_loading = false;

    int m_loadGeneration = 0; // 每次重新加载 +1，用于丢弃上一批的并发回调
    int m_activeParses = 0;   // 阶段一：正在飞行的名称解析任务数
    int m_metaDone = 0;       // 阶段一完成数（用于状态栏）
    int m_metaTotal = 0;

    // 阶段二：名称全部完成后才启动的图标队列
    QList<IconTask> m_iconQueue;
    QSet<QString> m_iconQueued;
    int m_activeIconLoads = 0;
    int m_iconDone = 0;
    int m_iconTotal = 0;

    // 图标按包名长期缓存（跨设备/跨 serial 复用），不随名称缓存一起过期
    QMap<QString, QPixmap> m_iconCacheByPkg;

    // 解析缓存：内存 + 磁盘持久化，避免窗口重开/重启后重复 pull
    QMap<QString, AppInfo> m_cache;
    QStringList m_cachedPkgs;  // 与表格行一一对应的包名顺序，缓存完整性以它为准
    bool m_verifying = false;  // 后台静默校验进行中，防止重复点击叠加 adb

    // 窗口关闭后置 false，使所有在飞的 adb 回调失效（避免访问已析构的窗口）
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    bool m_closing = false; // 用户已关闭窗口：仅隐藏，等在飞 adb 完成后再真正 delete
};

#endif // APKMANAGERWINDOW_H
