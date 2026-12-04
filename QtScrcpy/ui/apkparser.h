#ifndef APK_PARSER_H
#define APK_PARSER_H

#include <QByteArray>
#include <QImage>
#include <QString>
#include <QStringList>

struct ApkMeta
{
    QString label;
    QString version;
    QImage icon;
    QStringList iconPaths; // 图标候选路径（按配置顺序），供“名称先行、图标后加载”复用
    bool parsed = false;
};

// 从 AndroidManifest.xml + resources.arsc 得到图标候选路径（按配置顺序）。
QStringList apkIconPaths(const QByteArray &manifest, const QByteArray &arsc);

// 第一段：从 AndroidManifest.xml + resources.arsc 解析出名称、版本和图标候选路径。
// iconPaths 按顺序给出（不同密度/配置），调用方取第一个能解码的数据即可。
ApkMeta parseApkMeta(const QByteArray &manifest, const QByteArray &arsc,
                     const QByteArray &iconData, const QString &iconPathUsed);

// 兼容旧调用：直接从本地 APK 文件解析（内部用 QZipReader 读取三个部分）。
ApkMeta parseApkMetaFile(const QString &apkPath);

#endif // APK_PARSER_H
