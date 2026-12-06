#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QPrinter>
#include <QPrintDialog>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QUrl>
#include <QCloseEvent>
#include <QMouseEvent>
#include <QDrag>
#include <QImage>
#include <QStringList>
#include <fpdf_doc.h>
#include <fpdfview.h>
#include <xilou_view.h>
#include <xilou_convert.h>
#include <xilou_signature.h>
#include <xilou_errcode.h>
#include <xilou_logger.h>
#include <QScrollArea>
#include <QListWidget>
#include <QAction>
#include <QVector>
#include <QHash>
#include <map>

QT_BEGIN_NAMESPACE
namespace Ui { class MainWindow; }
QT_END_NAMESPACE

// ============================ 包管理器 ============================
class CPackageManager{
    XILOU_PACKAGE m_pkg;
    XILOU_DOCUMENT m_doc;
    std::map<int, XILOU_PAGE> m_pages;
    int doc_idx;
    QString m_fpath;
public:
    CPackageManager(QString fpath, QString /*password*/){
        m_fpath = fpath;
        m_pkg = xilou_OpenPackage(fpath.toUtf8().data(), NULL);
        m_doc = m_pkg ? xilou_LoadDocument(m_pkg, 0) : NULL;
        doc_idx = 0;
    }
    void ReleaseDoc(){
        if(m_doc){
            std::map<int, XILOU_PAGE>::iterator it = m_pages.begin();
            for(; it != m_pages.end(); ++it){
                xilou_DropPage(it->second);
            }
            m_pages.clear();
            xilou_DropDocument(m_doc);
            m_doc = NULL;
        }
    }
    ~CPackageManager(){ ReleaseDoc(); }
    QString GetFilePath() const { return m_fpath; }
    XILOU_DOCUMENT GetDoc(int index = 0){
        if(doc_idx != index && m_doc) ReleaseDoc();
        if(m_doc) return m_doc;
        m_doc = xilou_LoadDocument(m_pkg, index);
        doc_idx = index;
        return m_doc;
    }
    XILOU_PAGE GetPage(int index){
        std::map<int, XILOU_PAGE>::iterator it = m_pages.find(index);
        if(it != m_pages.end()) return it->second;
        XILOU_PAGE page = xilou_LoadPage(m_doc, index);
        if(page){ m_pages.insert(std::make_pair(index, page)); return page; }
        return NULL;
    }
};

// ============================ 页序表条目 ============================
struct PageEntry {
    CPackageManager *pkg      = nullptr;
    int              page     = 0;
    QImage           image;            // 独立图片页（pkg 为空时有效）
    int              rotation = 0;     // 顺时针 0/90/180/270
    bool             placeholder = false;
    PageEntry() = default;
    PageEntry(CPackageManager *p, int i) : pkg(p), page(i) {}
    explicit PageEntry(const QImage &img) : image(img) {}

    bool isImagePage() const { return pkg == nullptr && !image.isNull(); }
    void rotate90CW()        { rotation = (rotation + 90) % 360; }
};

// ============================ 多页网格 ============================
class PageGridWidget : public QListWidget
{
    Q_OBJECT
public:
    explicit PageGridWidget(QWidget *parent = nullptr);
signals:
    void orderChanged();

protected:
    bool viewportEvent(QEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent (QMouseEvent *e) override;
    void dragEnterEvent (QDragEnterEvent *e) override;
    void dragMoveEvent  (QDragMoveEvent  *e) override;
    void dragLeaveEvent (QDragLeaveEvent *e) override;
    void dropEvent      (QDropEvent      *e) override;
    void paintEvent     (QPaintEvent     *e) override;

private:
    static const char *kMimeType;
    QPoint     m_dragStartPos;
    QList<int> m_dragSrcRows;
    QList<QListWidgetItem*> m_dragItems;
    int        m_dropRow = -1;
    bool       m_pressOnItem = false;
};

// ============================ 主窗口 ============================
class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    MainWindow(QWidget *parent = nullptr);
    ~MainWindow();
    void openFile(const QString &filePath);
    void openPath(const QString &filePath);     // ★ 新增：按后缀分发
    void openPaths(const QStringList &filePaths);

protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private slots:
    void on_actionNew_triggered();
    void on_actionopen_triggered();
    void on_actionpre_triggered();
    void on_actionfirst_triggered();
    void on_actionnext_triggered();
    void on_actionlast_triggered();
    void on_actionzoomout_triggered();
    void on_actionzoomin_triggered();
    void on_actionToPDF_triggered();
    void on_actionverify_triggered();
    void on_actionImg2PDF_triggered();
    void on_mergeofd_triggered();
    void on_actionPrint_triggered();

    void setMultiPageMode(bool on);
    void onGridOrderChanged();
    void onDeleteSelectedPages();
    void onAddPagesFromFile();
    void onSaveAs();
    void updateActions();
    void onRotateSelectedPages();

private:
    void initView();
    void ConvertBetweenBGRAandRGBA(unsigned char *input, int pixel_width,
                                   int pixel_height, unsigned char *output);

    void clearAll();
    void appendDocument(const QString &filePath);
    void buildGridFromPages();
    QListWidgetItem *createGridItem(const PageEntry &e, int displayIndex, int id);
    QPixmap renderPageThumb(const PageEntry &e, int maxW, int maxH);
    void renumberGridItems();
    void markDirty();

    bool saveAsNewDocument(const QString &path);
    void applyGridScale();
    void fitToWindow();
    // ★ 新增辅助
    QSizeF  pageSize(const PageEntry &e);
    QImage  renderPageAtSize(const PageEntry &e, int w, int h);
    void    openImagesAsNewDocument(const QStringList &imagePaths);
    void    appendImages(const QStringList &imagePaths);
    void    syncPagesFromGrid();
    bool maybeSaveCurrentDocument();
    void dropBlankPlaceholderIfAny();
private:
    friend class CScrollArea;
    Ui::MainWindow *ui;

    CPackageManager        *m_pkg    = nullptr;
    QVector<CPackageManager*> m_pkgs;
    QVector<PageEntry>       m_pages;
    QHash<int, PageEntry>    m_pageById;
    int                      m_nextId = 0;

    int   m_curPage   = 0;
    bool  m_multiPage = false;
    float m_scale     = 1.0f;
    float m_gridScale = 1.0f;
    QImage m_pageImg;
    bool  m_dirty     = false;
    bool  m_untitled  = false;           // ★ 新增：新建未命名文档标记

    PageGridWidget *m_grid            = nullptr;
    QAction        *m_actionMultiPage = nullptr;
    QAction        *m_actionAddPage   = nullptr;
    QAction        *m_actionDeletePage = nullptr;
    QAction        *m_actionSave      = nullptr;
    QAction        *m_actionRotate    = nullptr;   // ★ 新增
    QAction *m_actionNew = nullptr;
    QStringList m_tempOfdFiles;   // 本次打开 OFD 时生成的临时文件，clearAll 时清理
};

// ============================ 单页滚动区 ============================
class CScrollArea : public QScrollArea
{
    Q_OBJECT
public:
    CScrollArea(QWidget *parent = nullptr);
    ~CScrollArea();

protected:
    void paintEvent(QPaintEvent *);

private slots:
    void onVscrollBarChange(int);
    void onHscrollBarChange(int);

private:
    MainWindow *m_window;
};

#endif // MAINWINDOW_H
