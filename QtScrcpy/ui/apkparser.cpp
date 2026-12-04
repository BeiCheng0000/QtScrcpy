#include "apkparser.h"

#include <QtGui/private/qzipreader_p.h>

#include <QDebug>
#include <QFile>

namespace
{
    // Android 二进制资源格式常量
    constexpr quint16 RES_STRING_POOL_TYPE = 0x0001;
    constexpr quint16 RES_TABLE_TYPE = 0x0002;
    constexpr quint16 RES_XML_START_ELEMENT_TYPE = 0x0102;
    constexpr quint16 RES_TABLE_PACKAGE_TYPE = 0x0200;
    constexpr quint16 RES_TABLE_TYPE_TYPE = 0x0201;
    constexpr quint8 RES_VALUE_TYPE_REFERENCE = 0x01;
    constexpr quint8 RES_VALUE_TYPE_STRING = 0x03;

    bool inRange(const QByteArray &d, qint64 off, qint64 len)
    {
        return off >= 0 && len >= 0 && off <= d.size() && len <= d.size() - off;
    }

    quint16 readU16(const QByteArray &d, int off)
    {
        return quint16(quint8(d.at(off))) | (quint16(quint8(d.at(off + 1))) << 8);
    }

    quint32 readU32(const QByteArray &d, int off)
    {
        return quint32(quint8(d.at(off))) | (quint32(quint8(d.at(off + 1))) << 8) |
               (quint32(quint8(d.at(off + 2))) << 16) | (quint32(quint8(d.at(off + 3))) << 24);
    }

    struct StringPool
    {
        QStringList strings;
        quint32 chunkSize = 0;

        QString value(quint32 idx) const
        {
            return idx < quint32(strings.size()) ? strings.at(int(idx)) : QString();
        }
    };

    StringPool readStringPool(const QByteArray &d, int off)
    {
        StringPool pool;
        if (!inRange(d, off, 28) || readU16(d, off) != RES_STRING_POOL_TYPE) {
            return pool;
        }
        const quint32 chunkSize = readU32(d, off + 4);
        if (chunkSize < 28 || !inRange(d, off, chunkSize)) {
            return pool;
        }
        const quint32 count = readU32(d, off + 8);
        const quint32 flags = readU32(d, off + 16);
        const quint32 strStart = readU32(d, off + 20);
        if (count > 200000 || strStart > chunkSize || 28 + count * 4 > chunkSize) {
            return pool;
        }
        pool.chunkSize = chunkSize;
        const bool utf8 = (flags & 0x100u) != 0;
        for (quint32 i = 0; i < count; ++i) {
            const quint32 rel = readU32(d, off + 28 + int(i) * 4);
            const qint64 pos = qint64(off) + strStart + rel;
            if (rel >= chunkSize - strStart || !inRange(d, pos, utf8 ? 2 : 2)) {
                pool.strings.append(QString());
                continue;
            }
            if (utf8) {
                int lenBytes = quint8(d.at(int(pos)));
                int p = int(pos) + 1;
                if (lenBytes & 0x80) {
                    if (!inRange(d, p, 1)) break;
                    lenBytes = ((lenBytes & 0x7f) << 8) | quint8(d.at(p++));
                }
                if (!inRange(d, p, 1)) break;
                int byteLen = quint8(d.at(p++));
                if (byteLen & 0x80) {
                    if (!inRange(d, p, 1)) break;
                    byteLen = ((byteLen & 0x7f) << 8) | quint8(d.at(p++));
                }
                if (inRange(d, p, byteLen)) {
                    pool.strings.append(QString::fromUtf8(d.constData() + p, byteLen));
                } else {
                    pool.strings.append(QString());
                }
            } else {
                int len = readU16(d, int(pos));
                int p = int(pos) + 2;
                if (len & 0x8000) {
                    if (!inRange(d, p, 2)) break;
                    len = ((len & 0x7fff) << 16) | readU16(d, p);
                    p += 2;
                }
                if (inRange(d, p, qint64(len) * 2)) {
                    QString s;
                    s.reserve(len);
                    for (int k = 0; k < len; ++k) {
                        s.append(QChar(readU16(d, p + k * 2)));
                    }
                    pool.strings.append(s);
                } else {
                    pool.strings.append(QString());
                }
            }
        }
        return pool;
    }

    struct AxmlInfo
    {
        QString versionName;
        QString labelLiteral;
        quint32 labelRef = 0;
        quint32 iconRef = 0;
    };

    AxmlInfo parseManifest(const QByteArray &data)
    {
        AxmlInfo info;
        if (!inRange(data, 0, 8) || readU16(data, 0) != 0x0003) {
            return info;
        }
        const StringPool strings = readStringPool(data, 8);
        int off = 8 + int(strings.chunkSize);
        while (inRange(data, off, 8)) {
            const quint16 type = readU16(data, off);
            const quint32 size = readU32(data, off + 4);
            if (size < 8 || !inRange(data, off, size)) {
                break;
            }
            if (type == RES_XML_START_ELEMENT_TYPE && inRange(data, off, 28)) {
                const QString tag = strings.value(readU32(data, off + 20));
                const bool isManifest = tag == QStringLiteral("manifest");
                const bool isApplication = tag == QStringLiteral("application");
                if (isManifest || isApplication) {
                    const int attrStart = readU16(data, off + 24);
                    const int attrSize = readU16(data, off + 26);
                    const int attrCount = readU16(data, off + 28);
                    const int base = off + 16 + attrStart;
                    if (attrSize >= 20 && inRange(data, base, qint64(attrCount) * attrSize)) {
                        for (int i = 0; i < attrCount; ++i) {
                            const int ap = base + i * attrSize;
                            const QString attr = strings.value(readU32(data, ap + 4));
                            const quint8 valueType = quint8(data.at(ap + 15));
                            const quint32 valueData = readU32(data, ap + 16);
                            if (isManifest && attr == QStringLiteral("versionName")) {
                                if (valueType == RES_VALUE_TYPE_STRING) {
                                    info.versionName = strings.value(valueData);
                                } else if (valueType == RES_VALUE_TYPE_REFERENCE) {
                                    info.versionName = QStringLiteral("@%1").arg(valueData, 0, 16);
                                }
                            } else if (isApplication && attr == QStringLiteral("label")) {
                                if (valueType == RES_VALUE_TYPE_STRING) {
                                    info.labelLiteral = strings.value(valueData);
                                } else if (valueType == RES_VALUE_TYPE_REFERENCE) {
                                    info.labelRef = valueData;
                                }
                            } else if (isApplication && attr == QStringLiteral("icon")) {
                                if (valueType == RES_VALUE_TYPE_REFERENCE) {
                                    info.iconRef = valueData;
                                }
                            }
                        }
                    }
                }
            }
            off += int(size);
        }
        return info;
    }

    class ArscResolver
    {
    public:
        explicit ArscResolver(const QByteArray &data) : m_data(data)
        {
            if (!inRange(data, 0, 12) || readU16(data, 0) != RES_TABLE_TYPE) {
                return;
            }
            m_global = readStringPool(data, 12);
            int off = 12 + int(m_global.chunkSize);
            while (inRange(data, off, 8)) {
                const quint16 type = readU16(data, off);
                const quint32 size = readU32(data, off + 4);
                if (size < 8 || !inRange(data, off, size)) {
                    break;
                }
                if (type == RES_TABLE_PACKAGE_TYPE && inRange(data, off, 288)) {
                    Package pkg;
                    pkg.offset = off;
                    pkg.size = size;
                    pkg.headerSize = readU16(data, off + 2);
                    pkg.id = quint8(data.at(off + 8));
                    pkg.types = readStringPool(data, off + int(readU32(data, off + 268)));
                    pkg.keys = readStringPool(data, off + int(readU32(data, off + 276)));
                    m_packages.append(pkg);
                }
                off += int(size);
            }
        }

        // 返回资源 ID 对应的所有候选值（不同配置/密度会有多份）
        QStringList valuesFor(quint32 resId) const
        {
            QStringList result;
            const quint8 wantedPkg = quint8((resId >> 24) & 0xff);
            const quint8 wantedType = quint8((resId >> 16) & 0xff);
            const quint16 wantedEntry = quint16(resId & 0xffff);
            for (const Package &pkg : m_packages) {
                if (pkg.id != wantedPkg) {
                    continue;
                }
                int off = pkg.offset + pkg.headerSize;
                const int end = pkg.offset + int(pkg.size);
                while (off + 20 <= end && inRange(m_data, off, 8)) {
                    const quint16 type = readU16(m_data, off);
                    const quint32 size = readU32(m_data, off + 4);
                    if (size < 20 || !inRange(m_data, off, size)) {
                        break;
                    }
                    if (type == RES_TABLE_TYPE_TYPE && quint8(m_data.at(off + 8)) == wantedType) {
                        const quint32 entryCount = readU32(m_data, off + 12);
                        const quint32 entriesStart = readU32(m_data, off + 16);
                        const int headerSize = readU16(m_data, off + 2);
                        if (wantedEntry < entryCount && headerSize >= 20 &&
                            inRange(m_data, off + headerSize, qint64(entryCount) * 4)) {
                            const quint32 entryOffset = readU32(m_data, off + headerSize + wantedEntry * 4);
                            if (entryOffset != 0xffffffff) {
                                const int ep = off + int(entriesStart) + int(entryOffset);
                                if (inRange(m_data, ep, 16)) {
                                    const quint16 flags = readU16(m_data, ep + 2);
                                    if ((flags & 0x0001) == 0) { // 非 complex entry
                                        const quint8 valueType = quint8(m_data.at(ep + 11));
                                        const quint32 valueData = readU32(m_data, ep + 12);
                                        if (valueType == RES_VALUE_TYPE_STRING) {
                                            const QString s = m_global.value(valueData);
                                            if (!s.isEmpty() && !result.contains(s)) {
                                                result.append(s);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    off += int(size);
                }
            }
            return result;
        }

    private:
        struct Package
        {
            int offset = 0;
            int size = 0;
            int headerSize = 288;
            quint8 id = 0;
            StringPool types;
            StringPool keys;
        };

        QByteArray m_data;
        StringPool m_global;
        QList<Package> m_packages;
    };
} // namespace

namespace
{
    struct ApkCore
    {
        QString label;
        QString version;
        QStringList iconPaths;
        bool parsed = false;
    };

    ApkCore parseApkCore(const QByteArray &manifest, const QByteArray &arscData)
    {
        ApkCore core;
        if (manifest.isEmpty()) {
            return core;
        }
        const AxmlInfo axml = parseManifest(manifest);
        core.version = axml.versionName;
        core.label = axml.labelLiteral;
        if (!arscData.isEmpty()) {
            const ArscResolver arsc(arscData);
            if (axml.labelRef) {
                const QStringList labels = arsc.valuesFor(axml.labelRef);
                if (!labels.isEmpty()) core.label = labels.first();
            }
            if (axml.iconRef) {
                core.iconPaths = arsc.valuesFor(axml.iconRef);
            }
        }
        core.parsed = !core.version.isEmpty() || !core.label.isEmpty();
        return core;
    }
} // namespace

QStringList apkIconPaths(const QByteArray &manifest, const QByteArray &arsc)
{
    return parseApkCore(manifest, arsc).iconPaths;
}

ApkMeta parseApkMeta(const QByteArray &manifest, const QByteArray &arscData,
                     const QByteArray &iconData, const QString &iconPathUsed)
{
    ApkMeta meta;
    const ApkCore core = parseApkCore(manifest, arscData);
    meta.parsed = core.parsed;
    meta.label = core.label;
    meta.version = core.version;
    meta.iconPaths = core.iconPaths;
    if (!iconPathUsed.isEmpty() && !iconData.isEmpty()) {
        meta.icon.loadFromData(iconData);
    }
    if (!meta.parsed) {
        qWarning() << "apk parser: no version/label found for" << iconPathUsed;
    }
    return meta;
}

ApkMeta parseApkMetaFile(const QString &apkPath)
{
    ApkMeta meta;
    QZipReader zip(apkPath);
    if (zip.status() != QZipReader::NoError) {
        qWarning() << "apk parser: cannot open" << apkPath << "status" << int(zip.status());
        return meta;
    }
    const QByteArray manifest = zip.fileData(QStringLiteral("AndroidManifest.xml"));
    const QByteArray arsc = zip.fileData(QStringLiteral("resources.arsc"));
    const ApkCore core = parseApkCore(manifest, arsc);
    meta.parsed = core.parsed;
    meta.label = core.label;
    meta.version = core.version;
    meta.iconPaths = core.iconPaths;
    for (const QString &path : core.iconPaths) {
        const QByteArray bytes = zip.fileData(path);
        if (bytes.isEmpty()) continue;
        if (meta.icon.loadFromData(bytes) && !meta.icon.isNull()) break;
    }
    return meta;
}
