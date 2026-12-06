#include "mainwindow.h"
#include "ui_mainwindow.h"
#include <QFileDialog>
#include <QMessageBox>
#include <QPainter>
#include <QScrollBar>
#include <QApplication>
#include <QPrintDialog>
#include <QFileInfo>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QUrl>
#include <QToolBar>
#include <QIcon>
#include <QListView>
#include <QPdfWriter>
#include <QPageSize>
#include <QMouseEvent>
#include <QDrag>
#include <QPushButton>
#include "img2pdf.h"
#include "ofdmerge.h"
#include <algorithm>   // std::sort以下四个linux系统需要的，windows无副作用
#include <functional>  // std::greater<int>
#include <QPixmap>     // QPixmap::fromImage / QIcon(QPixmap)
#include <QDir>        // QDir::homePath()
#include <QSettings>
#include <QScreen>
#include <QDebug>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUuid>
#include <QFile>
#include <QDir>
#include <cstring>
#include <zlib.h>

namespace {

struct ZipEntry {
    QByteArray name;
    quint16 flags      = 0;
    quint16 method     = 0;
    quint16 time       = 0;
    quint16 date       = 0;
    quint32 crc        = 0;
    quint32 compSize   = 0;
    quint32 uncompSize = 0;
    quint32 localOffset= 0;
    QByteArray data;   // 解压后的数据
};

static quint16 rd16(const char *p)
{
    return quint16(quint8(p[0])) | (quint16(quint8(p[1])) << 8);
}

static quint32 rd32(const char *p)
{
    return quint32(quint8(p[0]))
         | (quint32(quint8(p[1])) << 8)
         | (quint32(quint8(p[2])) << 16)
         | (quint32(quint8(p[3])) << 24);
}

static void wr16(QByteArray &b, quint16 v)
{
    b.append(char(v & 0xff));
    b.append(char((v >> 8) & 0xff));
}

static void wr32(QByteArray &b, quint32 v)
{
    b.append(char(v & 0xff));
    b.append(char((v >> 8) & 0xff));
    b.append(char((v >> 16) & 0xff));
    b.append(char((v >> 24) & 0xff));
}

static QByteArray inflateRawData(const QByteArray &in, int outSize, bool *ok)
{
    if (ok) *ok = false;
    if (outSize < 0) return QByteArray();
    if (outSize == 0) {
        if (ok) *ok = true;
        return QByteArray();
    }

    QByteArray out;
    out.resize(outSize);

    z_stream zs;
    std::memset(&zs, 0, sizeof(zs));

    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
        return QByteArray();

    zs.next_in  = reinterpret_cast<Bytef*>(const_cast<char*>(in.constData()));
    zs.avail_in = uInt(in.size());
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out= uInt(out.size());

    int ret = inflate(&zs, Z_FINISH);
    bool good = (ret == Z_STREAM_END && zs.total_out == uLong(outSize));

    inflateEnd(&zs);

    if (ok) *ok = good;
    return good ? out : QByteArray();
}

static bool readZipEntries(const QByteArray &zip,
                           QList<ZipEntry> &entries,
                           QString *err)
{
    if (zip.size() < 22) {
        if (err) *err = QStringLiteral("ZIP 文件过短");
        return false;
    }

    int eocd = -1;
    const int minPos = qMax(0, zip.size() - 22 - 65535);
    for (int i = zip.size() - 22; i >= minPos; --i) {
        if (rd32(zip.constData() + i) == 0x06054b50) {
            eocd = i;
            break;
        }
    }

    if (eocd < 0) {
        if (err) *err = QStringLiteral("未找到 ZIP EOCD");
        return false;
    }

    const quint16 count     = rd16(zip.constData() + eocd + 10);
    const quint32 cdOffset  = rd32(zip.constData() + eocd + 16);

    int p = int(cdOffset);
    entries.clear();
    entries.reserve(count);

    for (quint16 i = 0; i < count; ++i) {
        if (p + 46 > zip.size() || rd32(zip.constData() + p) != 0x02014b50) {
            if (err) *err = QStringLiteral("ZIP 中央目录损坏");
            return false;
        }

        ZipEntry e;
        e.flags      = rd16(zip.constData() + p + 8);
        e.method     = rd16(zip.constData() + p + 10);
        e.time       = rd16(zip.constData() + p + 12);
        e.date       = rd16(zip.constData() + p + 14);
        e.crc        = rd32(zip.constData() + p + 16);
        e.compSize   = rd32(zip.constData() + p + 20);
        e.uncompSize = rd32(zip.constData() + p + 24);
        e.localOffset= rd32(zip.constData() + p + 42);

        const quint16 nameLen    = rd16(zip.constData() + p + 28);
        const quint16 extraLen   = rd16(zip.constData() + p + 30);
        const quint16 commentLen = rd16(zip.constData() + p + 32);

        if (p + 46 + nameLen + extraLen + commentLen > zip.size()) {
            if (err) *err = QStringLiteral("ZIP 文件名越界");
            return false;
        }

        e.name = zip.mid(p + 46, nameLen);

        const int lp = int(e.localOffset);
        if (lp + 30 > zip.size() || rd32(zip.constData() + lp) != 0x04034b50) {
            if (err) *err = QStringLiteral("ZIP 本地头损坏");
            return false;
        }

        const quint16 lnameLen  = rd16(zip.constData() + lp + 26);
        const quint16 lextraLen = rd16(zip.constData() + lp + 28);
        const int dataOffset = lp + 30 + lnameLen + lextraLen;

        if (dataOffset < 0 || dataOffset + int(e.compSize) > zip.size()) {
            if (err) *err = QStringLiteral("ZIP 数据越界");
            return false;
        }

        QByteArray comp = zip.mid(dataOffset, int(e.compSize));

        if (e.method == 0) {
            e.data = comp;
        } else if (e.method == 8) {
            bool ok = false;
            e.data = inflateRawData(comp, int(e.uncompSize), &ok);
            if (!ok) {
                if (err) *err = QStringLiteral("ZIP deflate 解压失败");
                return false;
            }
        } else {
            if (err) *err = QStringLiteral("不支持的 ZIP 压缩方式: %1").arg(e.method);
            return false;
        }

        entries.append(e);
        p += 46 + nameLen + extraLen + commentLen;
    }

    return true;
}

static bool writeZipStore(const QString &path,
                          const QList<ZipEntry> &entries,
                          QString *err)
{
    if (entries.size() > 65535) {
        if (err) *err = QStringLiteral("ZIP 条目过多");
        return false;
    }

    QByteArray out;
    QByteArray cd;

    for (const ZipEntry &e : entries) {
        const QByteArray name = e.name;
        const QByteArray data = e.data;
        const quint16 flags = 0x0800; // UTF-8 文件名

        uLong c = crc32(0L, Z_NULL, 0);
        c = crc32(c, reinterpret_cast<const Bytef*>(data.constData()), uInt(data.size()));
        const quint32 crc = quint32(c);

        const quint32 localOffset = quint32(out.size());

        // local file header
        wr32(out, 0x04034b50);
        wr16(out, 20);
        wr16(out, flags);
        wr16(out, 0);          // store，不压缩
        wr16(out, e.time);
        wr16(out, e.date);
        wr32(out, crc);
        wr32(out, quint32(data.size()));
        wr32(out, quint32(data.size()));
        wr16(out, quint16(name.size()));
        wr16(out, 0);
        out.append(name);
        out.append(data);

        // central directory
        wr32(cd, 0x02014b50);
        wr16(cd, 20);
        wr16(cd, 20);
        wr16(cd, flags);
        wr16(cd, 0);          // store
        wr16(cd, e.time);
        wr16(cd, e.date);
        wr32(cd, crc);
        wr32(cd, quint32(data.size()));
        wr32(cd, quint32(data.size()));
        wr16(cd, quint16(name.size()));
        wr16(cd, 0);          // extra
        wr16(cd, 0);          // comment
        wr16(cd, 0);          // disk
        wr16(cd, 0);          // internal attr
        wr32(cd, 0);          // external attr
        wr32(cd, localOffset);
        cd.append(name);
    }

    const quint32 cdOffset = quint32(out.size());
    out.append(cd);

    // EOCD
    wr32(out, 0x06054b50);
    wr16(out, 0);
    wr16(out, 0);
    wr16(out, quint16(entries.size()));
    wr16(out, quint16(entries.size()));
    wr32(out, quint32(cd.size()));
    wr32(out, cdOffset);
    wr16(out, 0);

    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (err) *err = QStringLiteral("无法写入临时 OFD: %1").arg(f.errorString());
        return false;
    }

    if (f.write(out) != out.size()) {
        if (err) *err = QStringLiteral("写入临时 OFD 失败");
        return false;
    }

    if (!f.commit()) {
        if (err) *err = QStringLiteral("提交临时 OFD 失败: %1").arg(f.errorString());
        return false;
    }

    return true;
}

// 返回 true 表示 XML 被修改
static bool fillEmptyDocInfo(QString &xml)
{
    qDebug() << "[OFD] fillEmptyDocInfo: xml size =" << xml.size();

    // <ofd:DocInfo/>
    QRegularExpression reSelf(QStringLiteral(
        R"(<([A-Za-z_][\w.-]*:)?DocInfo\s*/>)"));
    QRegularExpressionMatch m = reSelf.match(xml);

    // <ofd:DocInfo>\s*</ofd:DocInfo>
    if (!m.hasMatch()) {
        QRegularExpression rePair(QStringLiteral(
            R"(<([A-Za-z_][\w.-]*:)?DocInfo\s*>\s*</(?:[A-Za-z_][\w.-]*:)?DocInfo\s*>)"));
        m = rePair.match(xml);
    }

    if (!m.hasMatch()) {
        qDebug() << "[OFD] DocInfo has content OR not found -> NOT modified";
        return false;
    }

    const QString prefix = m.captured(1);   // "ofd:" 或空

    // DocID 每个文档唯一，用随机 UUID
    const QString docId = QUuid::createUuid().toString(QUuid::WithoutBraces);

    // 完整字段（按你给的形式）
    const QString repl =
        QStringLiteral("<%1DocInfo>"
                       "<%1DocID>%2</%1DocID>"
                       "<%1Author>Founder</%1Author>"
                       "<%1CreationDate>2026-12-6</%1CreationDate>"
                       "<%1ModDate>2026-12-6</%1ModDate>"
                       "<%1Creator>WPS 文字</%1Creator>"
                       "<%1CustomDatas>"
                         "<%1CustomData Name=\"native_producer\">ksodomsdkqt_20250121</%1CustomData>"
                         "<%1CustomData Name=\"ICV\">BAD7DBB06FFEF2F0B449156B3AE376A4_41</%1CustomData>"
                       "</%1CustomDatas>"
                       "</%1DocInfo>")
            .arg(prefix, docId);

    xml = xml.left(m.capturedStart())
        + repl
        + xml.mid(m.capturedStart() + m.capturedLength());

    qDebug().noquote() << "[OFD] DocInfo filled:\n" << repl;
    return true;
}

static bool prepareOfdForOpen(const QString &srcPath,
                              QString *openPath,
                              QString *err)
{
    *openPath = srcPath;

    QFile f(srcPath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (err) *err = QStringLiteral("无法读取 OFD 文件: %1").arg(f.errorString());
        return false;
    }

    const QByteArray zip = f.readAll();
    f.close();

    QList<ZipEntry> entries;
    if (!readZipEntries(zip, entries, err))
        return false;

    int ofdXmlIndex = -1;
    for (int i = 0; i < entries.size(); ++i) {
        if (QString::fromUtf8(entries[i].name).compare(
                QStringLiteral("OFD.xml"), Qt::CaseInsensitive) == 0) {
            ofdXmlIndex = i;
            break;
        }
    }

    // 没有 OFD.xml 不处理，交给库自己判断
    if (ofdXmlIndex < 0)
        return true;

    QString xml = QString::fromUtf8(entries[ofdXmlIndex].data);

    // 只有 DocInfo 为空才修改
    if (!fillEmptyDocInfo(xml))
        return true;

    entries[ofdXmlIndex].data = xml.toUtf8();

    const QString tmpPath =
        QDir::tempPath()
        + QStringLiteral("/xyofd_")
        + QUuid::createUuid().toString(QUuid::WithoutBraces)
        + QStringLiteral(".ofd");

    if (!writeZipStore(tmpPath, entries, err))
        return false;

    *openPath = tmpPath;
    return true;
}

} // namespace
// ==================================================================
// PageGridWidget —— 自定义拖拽排序
// ==================================================================
const char *PageGridWidget::kMimeType = "application/x-pagegrid-drag";

PageGridWidget::PageGridWidget(QWidget *parent)
    : QListWidget(parent)
{
    setViewMode(QListView::IconMode);
    setFlow(QListView::LeftToRight);
    setWrapping(true);
    setResizeMode(QListView::Adjust);
    setMovement(QListView::Static);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setDragEnabled(false);                 // 内置拖拽不用
    setAcceptDrops(true);

    // ★ 关键：显式打开 viewport 的拖放接收，否则 Qt 内部会拒收我们的 QDrag
    viewport()->setAcceptDrops(true);
    viewport()->setMouseTracking(true);

    setDefaultDropAction(Qt::MoveAction);
    setDropIndicatorShown(false);
    setUniformItemSizes(false);
    setWordWrap(true);
    setIconSize(QSize(260, 360));
    setGridSize(QSize(290, 412));
    setSpacing(6);
    setFrameShape(QFrame::NoFrame);
    setAutoScroll(true);
    // ★ 新增：网格背景设为灰色（和单页模式观感一致）
        {
            const QColor gray(240, 240, 240);   // 可按需调深/调浅
            QPalette pal = viewport()->palette();
            pal.setColor(QPalette::Base,   gray);
            pal.setColor(QPalette::Window, gray);
            viewport()->setPalette(pal);
            viewport()->setAutoFillBackground(true);
        }
    // ★ 支持鼠标拖动框选多个页面
        setSelectionRectVisible(true);
}

// ★ 把 viewport 收到的 Drag/Drop 事件直接转到我们的处理函数
bool PageGridWidget::viewportEvent(QEvent *e)
{
    switch (e->type()) {
    case QEvent::DragEnter:
        dragEnterEvent(static_cast<QDragEnterEvent *>(e));
        return true;
    case QEvent::DragMove:
        dragMoveEvent(static_cast<QDragMoveEvent *>(e));
        return true;
    case QEvent::DragLeave:
        dragLeaveEvent(static_cast<QDragLeaveEvent *>(e));
        return true;
    case QEvent::Drop:
        dropEvent(static_cast<QDropEvent *>(e));
        return true;
    default:
        break;
    }
    return QListWidget::viewportEvent(e);
}

void PageGridWidget::mousePressEvent(QMouseEvent *e)
{
    if (e->button() == Qt::LeftButton)
    {
        m_dragStartPos = e->pos();

        // ★ 记录按下时是否落在 item 上
        QListWidgetItem *pressedItem = itemAt(e->pos());
        m_pressOnItem = (pressedItem != nullptr);

        // ★ 只在按下 item 时才准备拖拽
        m_dragItems.clear();
        if (m_pressOnItem &&
            !(e->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier)))
        {
            if (pressedItem->isSelected())
                m_dragItems = selectedItems();   // 点在已选中项 → 拖整组
            else
                m_dragItems.append(pressedItem); // 点在未选中项 → 只拖它
        }
    }
    else
    {
        m_pressOnItem = false;
    }

    // 交给基类：按下 item → 走选择/拖拽状态机；
    //           按下空白 → 准备启动橡皮筋框选
    QListWidget::mousePressEvent(e);
}

void PageGridWidget::mouseMoveEvent(QMouseEvent *e)
{
    if (!(e->buttons() & Qt::LeftButton)) {
        QListWidget::mouseMoveEvent(e);
        return;
    }

    // ★ 在空白处按下 → 让基类处理，画橡皮筋选框
    if (!m_pressOnItem) {
        QListWidget::mouseMoveEvent(e);
        return;
    }

    if ((e->pos() - m_dragStartPos).manhattanLength() < QApplication::startDragDistance()) {
        QListWidget::mouseMoveEvent(e);
        return;
    }

    // ---- 以下保持原样：自定义拖拽排序 ----
    QList<QListWidgetItem*> items = m_dragItems;
    if (items.isEmpty())
        items = selectedItems();

    if (items.isEmpty()) {
        QListWidget::mouseMoveEvent(e);
        return;
    }

    m_dragSrcRows.clear();
    for (QListWidgetItem *it : items) {
        int r = row(it);
        if (r >= 0)
            m_dragSrcRows.append(r);
    }
    std::sort(m_dragSrcRows.begin(), m_dragSrcRows.end());

    if (m_dragSrcRows.isEmpty()) {
        QListWidget::mouseMoveEvent(e);
        return;
    }

    QMimeData *md = new QMimeData;
    md->setData(kMimeType, QByteArray("1"));

    QDrag *drag = new QDrag(this);
    drag->setMimeData(md);

    // 组合缩略图 + 数量徽标
    QListWidgetItem *first = item(m_dragSrcRows.first());
    if (first && !first->icon().isNull())
    {
        const QPixmap base = first->icon().pixmap(iconSize());
        const int     n    = items.size();

        if (n > 1)
        {
            const int margin    = 6;
            const int badgeSize = 30;

            QPixmap combined(base.width()  + margin,
                             base.height() + margin);
            combined.fill(Qt::transparent);

            QPainter p(&combined);
            p.setRenderHint(QPainter::Antialiasing, true);

            p.drawPixmap(QRect(0, 0, base.width(), base.height()), base);

            QRect badgeRect(base.width()  - badgeSize + margin / 2,
                            base.height() - badgeSize + margin / 2,
                            badgeSize, badgeSize);

            p.setBrush(QColor(0, 120, 215));
            p.setPen(QPen(Qt::white, 2));
            p.drawEllipse(badgeRect);

            QFont f = p.font();
            f.setBold(true);
            f.setPointSize(n >= 100 ? 8 : (n >= 10 ? 10 : 12));
            p.setFont(f);
            p.setPen(Qt::white);
            p.drawText(badgeRect, Qt::AlignCenter, QString::number(n));
            p.end();

            drag->setPixmap(combined);
            drag->setHotSpot(QPoint(combined.width()  / 2,
                                    combined.height() / 2));
        }
        else
        {
            drag->setPixmap(base);
            drag->setHotSpot(QPoint(base.width()  / 2,
                                    base.height() / 2));
        }
    }

    drag->exec(Qt::MoveAction | Qt::CopyAction);

    m_dragSrcRows.clear();
    m_dragItems.clear();
    m_dropRow = -1;
    viewport()->update();
}
void PageGridWidget::dragEnterEvent(QDragEnterEvent *e)
{
    if (e->mimeData()->hasUrls()) { e->ignore(); return; }
    if (e->mimeData()->hasFormat(kMimeType)) {
        e->setDropAction(Qt::MoveAction);   // ★ 明确
        e->accept();
        return;
    }
    QListWidget::dragEnterEvent(e);
}

void PageGridWidget::dragMoveEvent(QDragMoveEvent *e)
{
    if (e->mimeData()->hasUrls()) { e->ignore(); return; }
    if (!e->mimeData()->hasFormat(kMimeType)) {
        QListWidget::dragMoveEvent(e);
        return;
    }

    const QPoint pos = e->pos();
    const QModelIndex idx = indexAt(pos);
    if (idx.isValid()) {
        QRect r = visualRect(idx);
        if (pos.x() > r.center().x())
            m_dropRow = idx.row() + 1;
        else
            m_dropRow = idx.row();
    } else {
        m_dropRow = count();
    }

    viewport()->update();
    e->setDropAction(Qt::MoveAction);       // ★ 明确
    e->accept();
}

void PageGridWidget::dragLeaveEvent(QDragLeaveEvent *e)
{
    m_dropRow = -1;
    viewport()->update();
    QListWidget::dragLeaveEvent(e);
}

void PageGridWidget::dropEvent(QDropEvent *e)
{
    if (e->mimeData()->hasUrls()) { e->ignore(); return; }
    if (!e->mimeData()->hasFormat(kMimeType)) {
        QListWidget::dropEvent(e);
        return;
    }
    if (m_dragSrcRows.isEmpty()) { e->ignore(); return; }

    int dropRow = (m_dropRow >= 0) ? m_dropRow : count();

    int insertRow = dropRow;
    for (int r : m_dragSrcRows)
        if (r < dropRow) insertRow--;

    QList<QListWidgetItem*> moved;
    for (int i = m_dragSrcRows.size() - 1; i >= 0; --i) {
        QListWidgetItem *it = takeItem(m_dragSrcRows[i]);
        if (it) moved.prepend(it);
    }
    for (int i = 0; i < moved.size(); ++i)
        insertItem(insertRow + i, moved[i]);

    clearSelection();
    for (QListWidgetItem *it : moved)
        it->setSelected(true);

    m_dropRow = -1;
    viewport()->update();

    e->setDropAction(Qt::MoveAction);       // ★ 明确
    e->accept();
    emit orderChanged();
}

void PageGridWidget::paintEvent(QPaintEvent *e)
{
    QListWidget::paintEvent(e);

    if (m_dropRow >= 0 && !m_dragSrcRows.isEmpty())
    {
        QPainter p(viewport());
        p.setPen(QPen(QColor(0, 120, 215), 3));

        int x = 0, y1 = 0, y2 = 0;
        if (m_dropRow < count()) {
            QRect r = visualRect(model()->index(m_dropRow, 0));
            x  = r.left() - 2;
            y1 = r.top();
            y2 = r.bottom();
        } else if (count() > 0) {
            QRect r = visualRect(model()->index(count() - 1, 0));
            x  = r.right() + 2;
            y1 = r.top();
            y2 = r.bottom();
        }
        if (y2 > y1)
            p.drawLine(x, y1, x, y2);
    }
}

// ==================================================================
// MainWindow
// ==================================================================
MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , ui(new Ui::MainWindow)
{
    ui->setupUi(this);
    // ★ 收紧工具栏按钮的 padding（UOS/统信默认 padding 太大）
    ui->toolBar->setStyleSheet(
        "QToolButton { padding: 2px 1px; margin: 0px; }"
    );
    ui->toolBar->setIconSize(QSize(18, 18));
    //ui->toolBar->setMovable(false);      // 防止误拖乱工具栏
    // ---- 重建单页滚动区 ----
    QWidget *oldArea = ui->scrollArea;
    ui->verticalLayout->removeWidget(oldArea);
    oldArea->hide();
    oldArea->deleteLater();

    ui->scrollArea = new CScrollArea(ui->centralwidget);
    ui->verticalLayout->addWidget(ui->scrollArea);

    xilou_InitLibrary();
    // 清理历史上残留的临时 OFD（旧版代码遗留，或崩溃遗留）
        {
            const QDir tmp(QDir::tempPath());
            for (const QFileInfo &fi : tmp.entryInfoList(
                     QStringList() << "xyofd_*.ofd", QDir::Files)) {
                    if (QFile::remove(fi.absoluteFilePath()))
                        qDebug() << "[OFD] startup removed stale temp:"
                                 << fi.absoluteFilePath();
            }
        }
    // ---- 多页网格视图 ----
    m_grid = new PageGridWidget(ui->centralwidget);
    m_grid->hide();
    ui->verticalLayout->addWidget(m_grid);

    connect(m_grid, &PageGridWidget::orderChanged,
            this,   &MainWindow::onGridOrderChanged);
    connect(m_grid, &QListWidget::itemSelectionChanged,
            this,   &MainWindow::updateActions);
    // ---- 工具栏新增按钮 ----
        m_actionNew = new QAction(tr("新建"), this);
        m_actionNew->setToolTip(tr("新建空白 PDF 文档（多页模式）"));
        connect(m_actionNew, &QAction::triggered,
                this,         &MainWindow::on_actionNew_triggered);
        ui->toolBar->addAction(m_actionNew);
    // ---- 工具栏新增按钮 ----
    m_actionMultiPage = new QAction(tr("多页"), this);
    m_actionMultiPage->setCheckable(true);
    m_actionMultiPage->setToolTip(tr("多页浏览：可多选、拖动排序、删除页面、添加页面"));
    connect(m_actionMultiPage, &QAction::toggled,
            this,              &MainWindow::setMultiPageMode);
    ui->toolBar->addAction(m_actionMultiPage);

    m_actionAddPage = new QAction(tr("添加页"), this);
    m_actionAddPage->setToolTip(tr("从本地 PDF / OFD 文件添加页面到末尾"));
    connect(m_actionAddPage, &QAction::triggered,
            this,            &MainWindow::onAddPagesFromFile);
    ui->toolBar->addAction(m_actionAddPage);

    m_actionDeletePage = new QAction(tr("删除页"), this);
    m_actionDeletePage->setToolTip(tr("删除选中的页面（不会自动保存）"));
    connect(m_actionDeletePage, &QAction::triggered,
            this,               &MainWindow::onDeleteSelectedPages);
    ui->toolBar->addAction(m_actionDeletePage);

    m_actionRotate = new QAction(tr("旋转"), this);
        m_actionRotate->setToolTip(tr("顺时针旋转选中页面 90°（多页模式）"));
        connect(m_actionRotate, &QAction::triggered,
                this,             &MainWindow::onRotateSelectedPages);
        ui->toolBar->addAction(m_actionRotate);

    m_actionSave = new QAction(tr("保存"), this);
    m_actionSave->setToolTip(tr("把当前页序（含增删/调整）另存为新文件"));
    connect(m_actionSave, &QAction::triggered,
            this,         &MainWindow::onSaveAs);
    ui->toolBar->addAction(m_actionSave);

    // ---- 拖放接收 ----
    setAcceptDrops(true);
    ui->scrollArea->setAcceptDrops(false);
    ui->scrollArea->viewport()->setAcceptDrops(false);

    updateActions();
}

MainWindow::~MainWindow()
{
    clearAll();
    delete ui;
    xilou_DestroyLibrary();
}
void MainWindow::fitToWindow()
{
    if (m_multiPage || m_pages.isEmpty()) return;

    const QSizeF ps = pageSize(m_pages.at(0));
    if (ps.width() > 0 && ps.height() > 0) {
        // 减去一点边距，让页面周围留白
        double winW = ui->scrollArea->viewport()->width() - 20;
        double winH = ui->scrollArea->viewport()->height() - 20;

        if (winW > 0 && winH > 0) {
            const double dpiScale = qApp->primaryScreen()->logicalDotsPerInch() / 72.0;
            double scaleX = winW / (ps.width() * dpiScale);
            double scaleY = winH / (ps.height() * dpiScale);

            // 取宽高缩放比较小的那个，保证页面完全可见
            m_scale = qMin(scaleX, scaleY);

            // 可以设置一个合理的缩放边界（比如限制打开时最高放大2倍，防止小图片撑满太糊）
            m_scale = qMin(m_scale, 2.0f);
            m_scale = qMax(m_scale, 0.1f);
        }
    }
}
void MainWindow::dropBlankPlaceholderIfAny()
{
    bool has = false;
    for (const PageEntry &e : m_pages) {
        if (e.placeholder) { has = true; break; }
    }
    if (!has) return;

    QVector<PageEntry> kept;
    kept.reserve(m_pages.size());
    for (const PageEntry &e : m_pages)
        if (!e.placeholder) kept.append(e);
    m_pages = kept;

    // 多页模式下同步刷新 grid（此时通常只剩 0 页，成本极低）
    if (m_multiPage && m_grid)
        buildGridFromPages();
}
void MainWindow::on_actionNew_triggered()
{
    // ① 有未保存修改先询问
    if (!maybeSaveCurrentDocument())
        return;

    // ② 清空全部页面与包
    clearAll();

    // ③ 生成一页 A4 空白页（595×842 pt @ 300 DPI）
    const double kDpi = 300.0;
    const int w = qRound(595.0 * kDpi / 72.0);   // 2479
    const int h = qRound(842.0 * kDpi / 72.0);   // 3508

    QImage blank(w, h, QImage::Format_ARGB32);
    blank.fill(0xFFFFFFFF);

    PageEntry entry(blank);
    entry.placeholder = true;
    m_pages.append(entry);
    m_curPage  = 0;
    m_untitled = true;
    m_dirty    = false;

    setWindowTitle(tr("新建文件.pdf[*]"));
    setWindowModified(false);

    // ④ 进入多页模式（若已在多页，直接重建；否则触发 setMultiPageMode(true)）
    if (m_actionMultiPage && !m_actionMultiPage->isChecked())
        m_actionMultiPage->setChecked(true);   // → setMultiPageMode(true) → buildGridFromPages
    else
        buildGridFromPages();

    updateActions();
}
void MainWindow::openImagesAsNewDocument(const QStringList &imagePaths)
{
    clearAll();

    for (const QString &path : imagePaths)
    {
        QImage img(path);
        if (img.isNull()) continue;
        if (img.format() != QImage::Format_ARGB32)
            img = img.convertToFormat(QImage::Format_ARGB32);
        m_pages.append(PageEntry(img));
    }

    if (m_pages.isEmpty())
    {
        QMessageBox::warning(this, tr("提示"), tr("所选图片无法加载。"));
        return;
    }

    m_untitled = true;
    setWindowTitle(tr("新建文件.pdf[*]"));
    m_dirty = true;
    setWindowModified(true);
    fitToWindow();
    // 进入多页模式
    if (m_actionMultiPage && !m_actionMultiPage->isChecked())
        m_actionMultiPage->setChecked(true);   // 触发 setMultiPageMode(true)
    else
        buildGridFromPages();

    updateActions();
}

void MainWindow::appendImages(const QStringList &imagePaths)
{
    // 预加载
    QVector<QImage> loaded;
    loaded.reserve(imagePaths.size());
    for (const QString &path : imagePaths) {
        QImage img(path);
        if (img.isNull()) continue;
        if (img.format() != QImage::Format_ARGB32)
            img = img.convertToFormat(QImage::Format_ARGB32);
        loaded.append(img);
    }
    if (loaded.isEmpty()) {
        QMessageBox::warning(this, tr("提示"), tr("所选图片无法加载。"));
        return;
    }

    // ★ 若当前只有新建的占位空白页，先移除它
    dropBlankPlaceholderIfAny();

    // 空了 → 按"打开图片文档"处理
    if (m_pages.isEmpty())
    {
        clearAll();
        for (const QImage &img : loaded)
            m_pages.append(PageEntry(img));

        m_untitled = true;
        m_dirty    = true;
        setWindowTitle(tr("新建文件.pdf[*]"));
        setWindowModified(true);
        fitToWindow();
        if (m_actionMultiPage && !m_actionMultiPage->isChecked())
            m_actionMultiPage->setChecked(true);
        else
            buildGridFromPages();

        updateActions();
        return;
    }

    // 有内容 → 追加到末尾
    if (!m_multiPage && m_actionMultiPage)
        m_actionMultiPage->setChecked(true);

    for (const QImage &img : loaded) {
        PageEntry e(img);
        m_pages.append(e);

        const int id = m_nextId++;
        m_pageById.insert(id, e);

        if (m_grid)
            m_grid->addItem(createGridItem(e, m_grid->count(), id));
    }

    renumberGridItems();
    markDirty();
    updateActions();
}
QSizeF MainWindow::pageSize(const PageEntry &e)
{
    if (e.isImagePage())
    {
        const QSize sz = e.image.size();
        // 图片按 300 DPI 换算成 pt，保证导出 PDF 时图片像素不被放大
        const double kDpi = 300.0;
        const double w = sz.width()  * 72.0 / kDpi;
        const double h = sz.height() * 72.0 / kDpi;
        const bool swap = (e.rotation == 90 || e.rotation == 270);
        return swap ? QSizeF(h, w) : QSizeF(w, h);
    }

    if (e.pkg)
    {
        XILOU_PAGE page = e.pkg->GetPage(e.page);
        if (!page) return QSizeF();

        const double w = xilou_GetPageWidth(page);
        const double h = xilou_GetPageHeight(page);
        if (w <= 0 || h <= 0) return QSizeF();

        const bool swap = (e.rotation == 90 || e.rotation == 270);
        return swap ? QSizeF(h, w) : QSizeF(w, h);
    }

    return QSizeF();
}

QImage MainWindow::renderPageAtSize(const PageEntry &e, int w, int h)
{
    if (w <= 0 || h <= 0) return QImage();

    const bool swap = (e.rotation == 90 || e.rotation == 270);
    const int rawW = swap ? h : w;
    const int rawH = swap ? w : h;
    if (rawW <= 0 || rawH <= 0) return QImage();

    QImage base;

    if (e.isImagePage())
    {
        base = e.image.scaled(rawW, rawH, Qt::KeepAspectRatio,
                              Qt::SmoothTransformation);
        if (base.isNull()) return QImage();

        if (base.width() != rawW || base.height() != rawH)
        {
            QImage canvas(rawW, rawH, QImage::Format_ARGB32);
            canvas.fill(0xFFFFFFFF);
            QPainter p(&canvas);
            p.drawImage((rawW - base.width())  / 2,
                        (rawH - base.height()) / 2, base);
            p.end();
            base = canvas;
        }
        else if (base.format() != QImage::Format_ARGB32)
        {
            base = base.convertToFormat(QImage::Format_ARGB32);
        }
    }
    else if (e.pkg)
    {
        XILOU_PAGE page = e.pkg->GetPage(e.page);
        if (!page) return QImage();

        base = QImage(rawW, rawH, QImage::Format_ARGB32);
        base.fill(0xFFFFFFFF);

        FPDF_BITMAP bitmap = FPDFBitmap_CreateEx(
            rawW, rawH, FPDFBitmap_BGRA,
            base.scanLine(0), base.bytesPerLine());

        if (bitmap)
        {
            xilou_RenderPageBitmap(bitmap, page, 0, 0, rawW, rawH, 0,
                                   XILOUPAGRRENDER_ANNOT);
            FPDFBitmap_Destroy(bitmap);
        }
    }
    else
    {
        return QImage();
    }

    if (e.rotation % 360 != 0)
        base = base.transformed(QTransform().rotate(e.rotation),
                                Qt::SmoothTransformation);

    // ★ 关键：严格保证返回尺寸 == 请求尺寸，避免 QIcon 内部缩放时
    //         出现 1~2px 舍入误差造成视觉裁剪
    if (base.width() != w || base.height() != h)
    {
        QImage canvas(w, h, QImage::Format_ARGB32);
        canvas.fill(0xFFFFFFFF);
        QPainter p(&canvas);
        p.drawImage((w - base.width()) / 2, (h - base.height()) / 2, base);
        p.end();
        base = canvas;
    }

    return base;
}

void MainWindow::syncPagesFromGrid()
{
    if (!m_grid) return;

    QVector<PageEntry> newOrder;
    newOrder.reserve(m_grid->count());

    for (int i = 0; i < m_grid->count(); ++i)
    {
        const int id = m_grid->item(i)->data(Qt::UserRole).toInt();
        if (m_pageById.contains(id))
            newOrder.append(m_pageById.value(id));
    }

    m_pages = newOrder;
}
// ------------------------------------------------------------------
// 打开 / 追加
// ------------------------------------------------------------------
void MainWindow::on_actionopen_triggered()
{
    QString filePath = QFileDialog::getOpenFileName(this, tr("打开"), tr(""),
                                                    tr("版式文件(*.pdf *.ofd)"));
    if (filePath.isEmpty())
        return;
    openFile(filePath);
}

void MainWindow::openFile(const QString &filePath)
{
    if (filePath.isEmpty())
        return;

    QString openPath = filePath;
    bool madeTempOfd = false;

    // 只有 OFD 才做 DocInfo 预处理
    if (QFileInfo(filePath).suffix().compare(QStringLiteral("ofd"),
                                             Qt::CaseInsensitive) == 0)
    {
        QString err;
        if (!prepareOfdForOpen(filePath, &openPath, &err))
        {
            QMessageBox::warning(this, tr("错误"),
                                 tr("预处理 OFD 文件失败：\n%1").arg(err));
            return;
        }

        madeTempOfd = (openPath != filePath);
    }
    qDebug() << "11111111111111111111:openPath" << openPath;
    qDebug() << "222222222222222222222filePath" << filePath;
    CPackageManager *pkg = new CPackageManager(openPath, QString());
    qDebug() << "333333333333333333333333333333333333";
    if (!pkg->GetDoc())
    {
        QMessageBox::information(this, tr("错误"), tr("文件打开失败！"));
        delete pkg;

        if (madeTempOfd)
            QFile::remove(openPath);

        return;
    }

    clearAll();

    m_pkgs.append(pkg);
    m_pkg = pkg;

    // 临时 OFD 要等 clearAll 之后再加，避免刚生成就被 clearAll 删掉
    if (madeTempOfd)
        m_tempOfdFiles.append(openPath);

    const int n = xilou_GetPageCount(pkg->GetDoc());
    for (int i = 0; i < n; ++i)
        m_pages.append(PageEntry(pkg, i));

    m_curPage = 0;
    m_dirty   = false;

    // 标题仍显示用户原始路径
    setWindowTitle(QString("XYOfdReader - %1[*]").arg(filePath));
    setWindowModified(false);

    fitToWindow();

    if (m_multiPage)
        buildGridFromPages();
    else
        initView();

    updateActions();
}
void MainWindow::openPath(const QString &filePath)
{
    const QString suffix = QFileInfo(filePath).suffix().toLower();
    if (suffix == "pdf" || suffix == "ofd")
        openFile(filePath);
    else if (suffix == "jpg" || suffix == "jpeg" ||
             suffix == "png" || suffix == "bmp")
        openImagesAsNewDocument(QStringList() << filePath);
    else
        openFile(filePath);   // 兜底尝试按文档打开
}
void MainWindow::openPaths(const QStringList &filePaths)
{
    if (filePaths.isEmpty()) return;

    // 只有一个文件，走原有逻辑
    if (filePaths.size() == 1) {
        openPath(filePaths.first());
        return;
    }

    // 区分文档和图片
    QStringList docs, images;
    for (const QString &filePath : filePaths) {
        const QString suffix = QFileInfo(filePath).suffix().toLower();
        if (suffix == "pdf" || suffix == "ofd")
            docs.append(filePath);
        else if (suffix == "jpg" || suffix == "jpeg" || suffix == "png" || suffix == "bmp")
            images.append(filePath);
    }

    // 情况 A：选中的全是图片 → 直接“新建多页文档”（满足你的需求）
    if (docs.isEmpty() && !images.isEmpty()) {
        openImagesAsNewDocument(images);
        return;
    }

    // 情况 B：包含文档（或者混合）→ 以第一个文档为底，其余追加
    clearAll();
    if (!docs.isEmpty()) {
        openFile(docs.first());
        for (int i = 1; i < docs.size(); ++i)
            appendDocument(docs[i]);
        if (!images.isEmpty())
            appendImages(images);
    } else {
        if (!images.isEmpty()) openImagesAsNewDocument(images);
    }
}
void MainWindow::appendDocument(const QString &filePath)
{
    if (filePath.isEmpty())
        return;

    CPackageManager *pkg = new CPackageManager(filePath, QString());
    if (!pkg->GetDoc())
    {
        QMessageBox::information(this, tr("错误"), tr("文件打开失败！"));
        delete pkg;
        return;
    }
    dropBlankPlaceholderIfAny();
    m_pkgs.append(pkg);
    if (!m_pkg)
        m_pkg = pkg;

    const int n = xilou_GetPageCount(pkg->GetDoc());
    for (int i = 0; i < n; ++i)
    {
        PageEntry e(pkg, i);
        m_pages.append(e);

        if (m_multiPage && m_grid)
        {
            const int id = m_nextId++;
            m_pageById.insert(id, e);
            m_grid->addItem(createGridItem(e, m_grid->count(), id));
        }
    }

    renumberGridItems();
    if (!m_multiPage)
        initView();

    markDirty();
    updateActions();
}

void MainWindow::clearAll()
{
    if (m_grid)
    {
        m_grid->blockSignals(true);
        m_grid->clear();
        m_grid->blockSignals(false);
    }

    m_pageById.clear();
    m_pages.clear();
    m_nextId = 0;

    for (CPackageManager *p : m_pkgs)
        delete p;
    m_pkgs.clear();
    m_pkg = nullptr;

    m_pageImg = QImage();
    m_curPage = 0;
    m_dirty   = false;
    setWindowModified(false);

    if (ui && ui->scrollArea)
        ui->scrollArea->viewport()->update();
    m_untitled = false;
}

void MainWindow::markDirty()
{
    if (!m_dirty)
    {
        m_dirty = true;
        setWindowModified(true);
    }
}

// ------------------------------------------------------------------
// 拖放
// ------------------------------------------------------------------
void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls())
        event->acceptProposedAction();
    else
        event->ignore();
}

void MainWindow::dropEvent(QDropEvent *event)
{
    const QMimeData *mime = event->mimeData();
    if (!mime->hasUrls()) { event->ignore(); return; }

    QStringList docs, images;
    for (const QUrl &url : mime->urls())
    {
        if (!url.isLocalFile()) continue;
        const QString filePath = url.toLocalFile();
        const QString suffix   = QFileInfo(filePath).suffix().toLower();

        if (suffix == "pdf" || suffix == "ofd")
            docs.append(filePath);
        else if (suffix == "jpg" || suffix == "jpeg" ||
                 suffix == "png" || suffix == "bmp")
            images.append(filePath);
    }

    // 优先处理文档（保持原逻辑）
    if (!docs.isEmpty())
    {
        const bool appendMode = m_multiPage && !m_pages.isEmpty();
        if (appendMode) appendDocument(docs.first());
        else            openFile(docs.first());
        event->acceptProposedAction();
        return;
    }

    // 处理图片
    if (!images.isEmpty())
    {
        if (m_pages.isEmpty())
            openImagesAsNewDocument(images);   // 启动/空文档 → 新建
        else
            appendImages(images);              // 已有文档 → 追加（内部会自动切多页）

        event->acceptProposedAction();
        return;
    }

    event->ignore();
}
bool MainWindow::maybeSaveCurrentDocument()
{
    if (!m_dirty || m_pages.isEmpty())
        return true;

    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(tr("未保存的更改"));
    box.setText(tr("当前文档有未保存的更改，是否保存？"));

    QPushButton *btnSave    = box.addButton(tr("保存"),   QMessageBox::AcceptRole);
    box.addButton(tr("不保存"), QMessageBox::DestructiveRole);
    QPushButton *btnCancel  = box.addButton(tr("取消"),   QMessageBox::RejectRole);

    box.setDefaultButton(btnSave);
    box.exec();

    QAbstractButton *clicked = box.clickedButton();

    if (clicked == btnSave)
    {
        onSaveAs();
        return !m_dirty;          // 取消保存 / 保存失败 → false
    }
    if (clicked == btnCancel)
        return false;

    return true;                  // 不保存 / 对话框被关闭 → 放行
}
// ------------------------------------------------------------------
// 关闭事件：未保存提示
// ------------------------------------------------------------------
void MainWindow::closeEvent(QCloseEvent *event)
{
    if (!maybeSaveCurrentDocument())
    {
        event->ignore();
        return;
    }
    event->accept();
}

// ------------------------------------------------------------------
// 单页渲染
// ------------------------------------------------------------------
void MainWindow::initView()
{
    if (m_multiPage)
        return;

    if (m_pages.isEmpty())
    {
        m_pageImg = QImage();
        ui->actionpagecount->setText(tr("0/0"));
        if (ui->actionscale) ui->actionscale->setText("100%"); // ★ 修复：清空时恢复默认
        if (ui->scrollArea) ui->scrollArea->viewport()->update();
        return;
    }

    m_curPage = qBound(0, m_curPage, m_pages.size() - 1);
    const PageEntry &e = m_pages.at(m_curPage);

    const QSizeF ps = pageSize(e);
    if (ps.width() < 1 || ps.height() < 1) return;

    // ★ 修复：引入屏幕 DPI 比例。标准的 100% 即 1pt = 1/72英寸，需要乘以当前屏幕的缩放比
    const double dpiScale = qApp->primaryScreen()->logicalDotsPerInch() / 72.0;
    const double pageW = ps.width()  * m_scale * dpiScale;
    const double pageH = ps.height() * m_scale * dpiScale;

    // 防止超大图渲染导致内存溢出（限制最大 8000x8000）
    int w = qMin(8000, int(pageW));
    int h = qMin(8000, int(pageH));
    if (w <= 0 || h <= 0) return;

    m_pageImg = renderPageAtSize(e, w, h);

    // ★ 修复：每次缩放/刷新视图时，同步更新工具栏的比例文字
    if (ui && ui->actionscale) {
        ui->actionscale->setText(tr("%1%").arg(m_scale * 100, 0, 'f', 0));
    }

    // 刷新单页视图
    if (ui && ui->scrollArea)
        ui->scrollArea->viewport()->update();
}

void MainWindow::ConvertBetweenBGRAandRGBA(unsigned char* input, int pixel_width,
                                           int pixel_height, unsigned char* output)
{
    int offset = 0;
    for (int y = 0; y < pixel_height; y++)
    {
        for (int x = 0; x < pixel_width; x++)
        {
            output[offset]     = input[offset + 2];
            output[offset + 1] = input[offset + 1];
            output[offset + 2] = input[offset];
            output[offset + 3] = input[offset + 3];
            offset += 4;
        }
    }
}

// ------------------------------------------------------------------
// 导航
// ------------------------------------------------------------------
void MainWindow::on_actionpre_triggered()
{
    if (m_multiPage || m_pages.isEmpty()) return;
    m_curPage = qMax(0, m_curPage - 1);
    initView();
    updateActions();
}

void MainWindow::on_actionfirst_triggered()
{
    if (m_multiPage || m_pages.isEmpty()) return;
    m_curPage = 0;
    initView();
    updateActions();
}

void MainWindow::on_actionnext_triggered()
{
    if (m_multiPage || m_pages.isEmpty()) return;
    m_curPage = qMin(m_pages.size() - 1, m_curPage + 1);
    initView();
    updateActions();
}

void MainWindow::on_actionlast_triggered()
{
    if (m_multiPage || m_pages.isEmpty()) return;
    m_curPage = m_pages.size() - 1;
    initView();
    updateActions();
}

void MainWindow::on_actionzoomout_triggered() // ★ 放大按钮
{
    if (m_multiPage)
    {
        m_gridScale = qMin<float>(4.0f, m_gridScale + 0.1f);
        applyGridScale();
    }
    else
    {
        m_scale = qMin<float>(10.0f, m_scale + 0.1f); // 最大放大 10 倍
        initView();
    }
}

void MainWindow::on_actionzoomin_triggered() // ★ 缩小按钮
{
    if (m_multiPage)
    {
        m_gridScale = qMax<float>(0.2f, m_gridScale - 0.1f);
        applyGridScale();
    }
    else
    {
        m_scale = qMax<float>(0.1f, m_scale - 0.1f);  // 最小缩小 0.1 倍
        initView();
    }
}
void MainWindow::applyGridScale()
{
    if (!m_grid) return;

    const int iw = qMax(80,  int(260 * m_gridScale));
    const int ih = qMax(112, int(360 * m_gridScale));
    m_grid->setIconSize(QSize(iw, ih));
    m_grid->setGridSize(QSize(iw + 30, ih + 52));

    const qreal dpr = m_grid->devicePixelRatioF();
    const int tw = int(iw * dpr);
    const int th = int(ih * dpr);

    m_grid->blockSignals(true);
    for (int i = 0; i < m_grid->count(); ++i)
    {
        QListWidgetItem *it = m_grid->item(i);
        const int id = it->data(Qt::UserRole).toInt();
        if (!m_pageById.contains(id)) continue;

        QPixmap pm = renderPageThumb(m_pageById.value(id), tw, th);
        if (pm.isNull()) continue;
        if (dpr != 1.0) pm.setDevicePixelRatio(dpr);
        it->setIcon(QIcon(pm));
        it->setSizeHint(QSize(iw + 16, ih + 36));   // ★ 同步更新 sizeHint
    }
    m_grid->blockSignals(false);
    m_grid->viewport()->update();

    ui->actionscale->setText(tr("%1%").arg(m_gridScale * 100, 0, 'f', 0));
}
// ------------------------------------------------------------------
// 打印：按 m_pages 顺序输出
// ------------------------------------------------------------------
void MainWindow::on_actionPrint_triggered()
{
    if (m_pages.isEmpty())
    {
        QMessageBox::information(this, tr("提示"), tr("请先打开文件！"));
        return;
    }

    QPrinter printer(QPrinter::HighResolution);
    if (m_pkg)
        printer.setDocName(QFileInfo(m_pkg->GetFilePath()).fileName());

    QPrintDialog dlg(&printer, this);
    dlg.setWindowTitle(tr("打印"));
    if (dlg.exec() != QDialog::Accepted)
        return;

    QApplication::setOverrideCursor(Qt::WaitCursor);

    QPainter painter;
    if (!painter.begin(&printer))
    {
        QApplication::restoreOverrideCursor();
        QMessageBox::warning(this, tr("错误"), tr("无法初始化打印机！"));
        return;
    }

    const int pageCount = m_pages.size();

    for (int i = 0; i < pageCount; ++i)
    {
        if (i > 0)
            printer.newPage();

        const PageEntry &e = m_pages.at(i);
        if (!e.pkg) continue;

        XILOU_PAGE page = e.pkg->GetPage(e.page);
        if (!page) continue;

        const double pageW = xilou_GetPageWidth(page);
        const double pageH = xilou_GetPageHeight(page);

        double scale = printer.resolution() / 72.0;
        if (scale < 1.0) scale = 1.0;

        const double MAX_DIM = 5000.0;
        if (pageW * scale > MAX_DIM || pageH * scale > MAX_DIM)
        {
            double s = qMin(MAX_DIM / (pageW * scale), MAX_DIM / (pageH * scale));
            scale *= s;
        }

        int imgW = qMax(1, qRound(pageW * scale));
        int imgH = qMax(1, qRound(pageH * scale));

        QImage img(imgW, imgH, QImage::Format_ARGB32);
        img.fill(0xFFFFFFFF);

        FPDF_BITMAP bitmap = FPDFBitmap_CreateEx(imgW, imgH, FPDFBitmap_BGRA,
                                                 img.scanLine(0), img.bytesPerLine());
        if (bitmap)
        {
            xilou_RenderPageBitmap(bitmap, page, 0, 0, imgW, imgH, 0,
                                   XILOUPAGRRENDER_ANNOT);
            FPDFBitmap_Destroy(bitmap);
        }

        QRectF pageRect = printer.pageRect(QPrinter::DevicePixel);
        double scaleX = pageRect.width()  / imgW;
        double scaleY = pageRect.height() / imgH;
        double drawScale = qMin(scaleX, scaleY);
        double drawW = imgW * drawScale;
        double drawH = imgH * drawScale;
        double x = pageRect.x() + (pageRect.width()  - drawW) / 2.0;
        double y = pageRect.y() + (pageRect.height() - drawH) / 2.0;

        painter.drawImage(QRectF(x, y, drawW, drawH), img);
    }

    painter.end();
    QApplication::restoreOverrideCursor();
}

// ==================================================================
// CScrollArea
// ==================================================================
CScrollArea::CScrollArea(QWidget *parent):
    QScrollArea(parent)
{
    m_window = qobject_cast<MainWindow*>(window());
    setFrameStyle(QScrollArea::NoFrame);
    connect(verticalScrollBar(),   SIGNAL(valueChanged(int)), this, SLOT(onVscrollBarChange(int)));
    connect(horizontalScrollBar(), SIGNAL(valueChanged(int)), this, SLOT(onHscrollBarChange(int)));
}

CScrollArea::~CScrollArea()
{
}

void CScrollArea::paintEvent(QPaintEvent *)
{
    QPainter painter(viewport());

    if (!m_window || m_window->m_pageImg.isNull())
    {
        QColor textColor(140, 140, 140);
        painter.setPen(textColor);

        QFont font = painter.font();
        font.setPointSize(14);
        painter.setFont(font);

        painter.drawText(viewport()->rect(),
                         Qt::AlignCenter | Qt::TextWordWrap,
                         QStringLiteral("您可以拖动.ofd或.pdf文件到这里，点击打开按钮"));
        return;
    }

    int pageW = m_window->m_pageImg.width();
    int pageH = m_window->m_pageImg.height();
    int deltaX = 0;
    int deltaY = 0;

    if (pageW < width())
        deltaX = (width() - pageW) * 0.5;
    else
        deltaX = -horizontalScrollBar()->value();

    if (pageH < height())
        deltaY = (height() - pageH) * 0.5;
    else
        deltaY = -verticalScrollBar()->value();

    painter.drawImage(deltaX, deltaY, m_window->m_pageImg);
}

void CScrollArea::onVscrollBarChange(int) { viewport()->update(); }
void CScrollArea::onHscrollBarChange(int) { viewport()->update(); }

// ==================================================================
// 多页模式
// ==================================================================
void MainWindow::setMultiPageMode(bool on)
{
    if (m_multiPage == on)
        return;

    m_multiPage = on;

    if (on)
    {
        buildGridFromPages();
        ui->scrollArea->hide();
        m_grid->show();
    }
    else
    {
        const QList<QListWidgetItem*> sel = m_grid->selectedItems();
        if (!sel.isEmpty())
        {
            int row = m_grid->row(sel.first());
            if (row >= 0 && row < m_pages.size())
                m_curPage = row;
        }
        m_grid->hide();
        ui->scrollArea->show();
        fitToWindow();
        initView();
    }

    updateActions();
}

void MainWindow::buildGridFromPages()
{
    if (!m_grid) return;

    m_grid->blockSignals(true);
    m_grid->clear();
    m_pageById.clear();
    m_nextId = 0;

    for (int i = 0; i < m_pages.size(); ++i)
    {
        const int id = m_nextId++;
        m_pageById.insert(id, m_pages.at(i));
        m_grid->addItem(createGridItem(m_pages.at(i), i, id));
    }

    m_grid->blockSignals(false);

    if (m_curPage >= 0 && m_curPage < m_grid->count())
        m_grid->setCurrentRow(m_curPage);
}

QListWidgetItem *MainWindow::createGridItem(const PageEntry &e, int displayIndex, int id)
{
    const QSize isz = m_grid ? m_grid->iconSize() : QSize(260, 360);

    // ★ 按 iconSize × dpr 渲染（不放大），pixmap 逻辑尺寸严格 ≤ iconSize
    //   QIcon 请求 iconSize 时直接返回原图，delegate 居中绘制，绝不裁切
    const qreal dpr = m_grid ? m_grid->devicePixelRatioF() : 1.0;
    const int tw = int(isz.width()  * dpr);
    const int th = int(isz.height() * dpr);

    QPixmap pm = renderPageThumb(e, tw, th);
    if (dpr != 1.0 && !pm.isNull())
        pm.setDevicePixelRatio(dpr);

    QListWidgetItem *it = new QListWidgetItem(QIcon(pm),
                                              tr("第 %1 页").arg(displayIndex + 1));
    it->setData(Qt::UserRole, id);
    it->setTextAlignment(Qt::AlignHCenter);
    // ★ 显式尺寸，避免第一项 sizeHint 缓存影响后续布局
    it->setSizeHint(QSize(isz.width() + 16, isz.height() + 36));
    it->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable |
                 Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled);
    return it;
}
void MainWindow::onRotateSelectedPages()
{
    if (!m_multiPage || !m_grid) return;

    const QList<QListWidgetItem*> sel = m_grid->selectedItems();
    if (sel.isEmpty())
    {
        QMessageBox::information(this, tr("提示"), tr("请先选择要旋转的页面。"));
        return;
    }

    const QSize isz = m_grid->iconSize();
    const qreal dpr = m_grid->devicePixelRatioF();
    const int tw = int(isz.width()  * dpr);
    const int th = int(isz.height() * dpr);

    // ① 改 rotation（数据源 m_pageById）
    QList<QListWidgetItem*> changed;
    changed.reserve(sel.size());
    for (QListWidgetItem *it : sel)
    {
        const int id = it->data(Qt::UserRole).toInt();
        if (!m_pageById.contains(id)) continue;
        m_pageById[id].rotate90CW();
        changed.append(it);
    }
    if (changed.isEmpty()) return;

    syncPagesFromGrid();

    // ② 只重渲染这几项（不重建整张 grid）
    m_grid->blockSignals(true);
    for (QListWidgetItem *it : changed)
    {
        const int id = it->data(Qt::UserRole).toInt();
        if (!m_pageById.contains(id)) continue;

        QPixmap pm = renderPageThumb(m_pageById.value(id), tw, th);
        if (pm.isNull()) continue;
        if (dpr != 1.0) pm.setDevicePixelRatio(dpr);

        it->setIcon(QIcon(pm));
    }
    m_grid->blockSignals(false);

    // ③ 重排 + 整块刷新（成本可控，不会卡）
    m_grid->doItemsLayout();
    m_grid->viewport()->update();

    markDirty();
    updateActions();
}
QPixmap MainWindow::renderPageThumb(const PageEntry &e, int maxW, int maxH)
{
    const QSizeF ps = pageSize(e);
    if (ps.width() <= 0 || ps.height() <= 0)
        return QPixmap();

    // ★ 用 floor 而不是 round，配合 renderPageAtSize 的内部白边，
    //    保证缩略图严格落在 maxW×maxH 内，不会被图标槽裁剪
    const double s = qMin(double(maxW) / ps.width(),
                          double(maxH) / ps.height());
    const int w = qMax(1, int(ps.width()  * s));
    const int h = qMax(1, int(ps.height() * s));

    QImage img = renderPageAtSize(e, w, h);
    if (img.isNull()) return QPixmap();
    return QPixmap::fromImage(img);
}

void MainWindow::onGridOrderChanged()
{
    syncPagesFromGrid();
    renumberGridItems();
    markDirty();
    updateActions();
}

void MainWindow::renumberGridItems()
{
    if (!m_grid) return;
    for (int i = 0; i < m_grid->count(); ++i)
        m_grid->item(i)->setText(tr("第 %1 页").arg(i + 1));
}

void MainWindow::onDeleteSelectedPages()
{
    if (!m_multiPage || !m_grid)
        return;

    const QList<QListWidgetItem*> sel = m_grid->selectedItems();
    if (sel.isEmpty())
    {
        QMessageBox::information(this, tr("提示"), tr("请先选择要删除的页面。"));
        return;
    }

    QList<int> rows;
    rows.reserve(sel.size());
    for (QListWidgetItem *it : sel)
        rows.append(m_grid->row(it));
    std::sort(rows.begin(), rows.end(), std::greater<int>());

    for (int row : rows)
    {
        if (row >= 0 && row < m_grid->count())
            delete m_grid->takeItem(row);
    }

    onGridOrderChanged();     // 已包含 renumber + markDirty + updateActions

    if (m_pages.isEmpty())
    {
        m_pageImg = QImage();
        setWindowTitle(tr("XYOfdReader"));
        setWindowModified(false);
        m_dirty = false;
        if (ui->scrollArea) ui->scrollArea->viewport()->update();
    }

    updateActions();
}

void MainWindow::onAddPagesFromFile()
{
    // ★ 读取上次选择的文件夹
    QSettings settings(QStringLiteral("XYOfdReader"), QStringLiteral("XYOfdReader"));
    const QString lastDir = settings.value(QStringLiteral("lastAddPageDir")).toString();

    const QStringList files = QFileDialog::getOpenFileNames(
        this,
        tr("选择要添加页面的文件"),
        lastDir,                                   // ★ 默认打开这里
        tr("支持的文件(*.pdf *.ofd *.jpg *.jpeg *.png *.bmp);;"
           "版式文件(*.pdf *.ofd);;"
           "图像文件(*.jpg *.jpeg *.png *.bmp);;"
           "所有文件(*.*)"));
    if (files.isEmpty())
        return;

    // ★ 记住本次选中的文件夹
    settings.setValue(QStringLiteral("lastAddPageDir"),
                      QFileInfo(files.first()).absolutePath());

    QStringList docs, images;
    for (const QString &f : files) {
        const QString suffix = QFileInfo(f).suffix().toLower();
        if (suffix == "pdf" || suffix == "ofd")
            docs.append(f);
        else if (suffix == "jpg" || suffix == "jpeg" ||
                 suffix == "png" || suffix == "bmp")
            images.append(f);
    }

    // 文档、图片分开处理；append* 内部都会先 drop 占位页
    for (const QString &d : docs)
        appendDocument(d);

    if (!images.isEmpty())
        appendImages(images);
}

// ==================================================================
// 保存为新的文件
// ==================================================================
void MainWindow::onSaveAs()
{
    if (m_pages.isEmpty())
    {
        QMessageBox::information(this, tr("提示"), tr("没有可保存的内容。"));
        return;
    }

    QString defaultPath;
    if (m_pkg)
    {
        QFileInfo fi(m_pkg->GetFilePath());
        defaultPath = fi.absolutePath() + "/" + fi.completeBaseName() + "_new.pdf";
    }
    else if (m_untitled)
    {
        defaultPath = QDir::homePath() + "/新建文件.pdf";
    }

    const QString savePath = QFileDialog::getSaveFileName(
        this, tr("保存为"), defaultPath,
        tr("PDF文件(*.pdf);;OFD文件(*.ofd)"));
    if (savePath.isEmpty())
        return;

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const bool ok = saveAsNewDocument(savePath);
    QApplication::restoreOverrideCursor();

    if (ok)
    {
        m_dirty = false;
        if (m_untitled)
        {
            m_untitled = false;
            setWindowTitle(QString("XYOfdReader - %1[*]").arg(savePath));
        }
        setWindowModified(false);
        QMessageBox::information(this, tr("提示"), tr("保存成功！"));
    }
    else
    {
        QMessageBox::warning(this, tr("错误"), tr("保存失败！"));
    }
}

// 逐页渲染 → 按当前页序写 PDF
bool MainWindow::saveAsNewDocument(const QString &path)
{
    if (m_pages.isEmpty()) return false;

    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix != "pdf")
    {
        QMessageBox::warning(this, tr("提示"),
            tr("当前版本保存仅支持 PDF 格式。\n"
               "如需 OFD，请先保存为 PDF，再使用「转换」功能。"));
        return false;
    }

    QVector<QImage> images;
    QVector<QSizeF> pageSizes;

    for (const PageEntry &e : m_pages)
    {
        if (!e.pkg && !e.isImagePage()) continue;

        const QSizeF ps = pageSize(e);
        if (ps.width() <= 0 || ps.height() <= 0) continue;

        // 300 DPI：对 pkg 页 = 原 pt×4.17；对 image 页 = 原图像素 1:1
        double scale = 300.0 / 72.0;
        const double MAX_DIM = 5000.0;
        if (ps.width() * scale > MAX_DIM || ps.height() * scale > MAX_DIM)
        {
            const double s = qMin(MAX_DIM / (ps.width()  * scale),
                                  MAX_DIM / (ps.height() * scale));
            scale *= s;
        }

        const int imgW = qMax(1, qRound(ps.width()  * scale));
        const int imgH = qMax(1, qRound(ps.height() * scale));

        QImage img = renderPageAtSize(e, imgW, imgH);
        if (img.isNull()) continue;

        images.append(img);
        pageSizes.append(ps);
    }

    if (images.isEmpty()) return false;

    QPdfWriter writer(path);
    writer.setResolution(300);

    QPageSize ps0(QSizeF(pageSizes[0].width(), pageSizes[0].height()),
                  QPageSize::Point, QString(), QPageSize::ExactMatch);
    writer.setPageSize(ps0);

    QPainter painter;
    if (!painter.begin(&writer)) return false;

    for (int i = 0; i < images.size(); ++i)
    {
        if (i > 0) writer.newPage();
        const QRectF target(0, 0, writer.width(), writer.height());
        painter.drawImage(target, images[i]);
    }
    painter.end();
    return true;
}

// ==================================================================
// 按钮状态 & 页码刷新
// ==================================================================
void MainWindow::updateActions()
{
    const bool multi  = m_multiPage;
    const bool hasDoc = !m_pages.isEmpty();

    // —— 让页码与当前选中同步 ——
    if (multi && m_grid && !m_grid->selectedItems().isEmpty())
    {
        int row = m_grid->row(m_grid->selectedItems().first());
        if (row >= 0 && row < m_pages.size())
            m_curPage = row;
    }
    if (hasDoc)
        m_curPage = qBound(0, m_curPage, m_pages.size() - 1);

    // —— 更新工具栏页码显示 ——
    if (hasDoc)
        ui->actionpagecount->setText(tr("%1/%2").arg(m_curPage + 1).arg(m_pages.size()));
    else
        ui->actionpagecount->setText(tr("0/0"));

    // —— 单页/多页按钮启用状态 ——
    ui->actionpre->setEnabled(!multi && hasDoc);
    ui->actionnext->setEnabled(!multi && hasDoc);
    ui->actionfirst->setEnabled(!multi && hasDoc);
    ui->actionlast->setEnabled(!multi && hasDoc);
    ui->actionzoomout->setEnabled(hasDoc);
    ui->actionzoomin->setEnabled(hasDoc);

    ui->actionToPDF->setEnabled(m_pkg != nullptr);
    ui->actionverify->setEnabled(m_pkg != nullptr);
    ui->actionPrint->setEnabled(hasDoc);

    if (m_actionDeletePage)
        m_actionDeletePage->setEnabled(multi && m_grid &&
                                       !m_grid->selectedItems().isEmpty());
    if (m_actionAddPage)
        m_actionAddPage->setEnabled(true);
    if (m_actionSave)
        m_actionSave->setEnabled(hasDoc);
    if (m_actionRotate)
            m_actionRotate->setEnabled(multi && m_grid &&
                                       !m_grid->selectedItems().isEmpty());
}

// ==================================================================
// 其它功能
// ==================================================================
void MainWindow::on_actionToPDF_triggered()
{
    if (!m_pkg)
    {
        QMessageBox::information(this, tr("提示"), tr("请先打开文件！"));
        return;
    }

    QString save2 = QFileDialog::getSaveFileName(this, tr("Save File"),
                                                 "",
                                                 tr("版式文件(*.pdf *.ofd *.txt)"));
    if (save2.isEmpty())
        return;

    xilou_Convert(m_pkg->GetFilePath().toUtf8().data(),
                  save2.toUtf8().data(),
                  QString("*").toUtf8().data());
}

void MainWindow::on_actionverify_triggered()
{
    if (!m_pkg || !m_pkg->GetDoc()) return;

        // 先判断文件类型：Xilou 签章解析仅对 OFD 有效
        const QString suffix = QFileInfo(m_pkg->GetFilePath()).suffix().toLower();
        if (suffix != "ofd") {
            QMessageBox::information(this, "verify",
                "验章功能仅支持 OFD 文件。PDF 文件无内置签章解析能力。");
            return;
        }
        long count = xilou_docsign_count(m_pkg->GetDoc());
        QString allmsg;
        QString verify_msg("");

        if (count < 0)
        {
            QMessageBox::information(NULL, "verify", "error! not support");
            return;
        }
        if (count == 0)
        {
            QMessageBox::information(NULL, "verify", "no signature!");
            return;
        }

        while (count > 0)
        {
            unsigned long vret = xilou_verify(m_pkg->GetDoc(), count - 1);
            if (vret != XILOU_E_SUC)
            {
                unsigned char *utf8_msg;
                size_t len = xilou_sig_errmsg(m_pkg->GetDoc(), count - 1, &utf8_msg);
                verify_msg = QString::fromUtf8((const char *)utf8_msg, len);
            }
            allmsg += QString("sign[%1] verify result[%2] message[%3]\r\n\r\n")
                          .arg(count - 1)
                          .arg(vret == XILOU_E_SUC ? "success" : "failed")
                          .arg(verify_msg);
            count--;
        }
        QMessageBox::information(NULL, "verify", allmsg);
}

void MainWindow::on_actionImg2PDF_triggered()
{
    img2pdf dlg;
    dlg.exec();
}

void MainWindow::on_mergeofd_triggered()
{
    ofdmerge dlg;
    dlg.exec();
}
