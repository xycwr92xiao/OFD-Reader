#include "mainwindow.h"
#include <QApplication>
#include <QFileInfo>
#include <QTextCodec>
#include <QIcon>

int main(int argc, char *argv[])
{
    QApplication a(argc, argv);

    // ---- 编码：Qt5 才需要，Qt6 已默认 UTF-8 ----
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QTextCodec *codec = QTextCodec::codecForLocale();   // ★ 用 locale，"system" 在 Linux 可能返回 null
    if (codec)
        QTextCodec::setCodecForLocale(codec);
#endif

    // ---- 图标：Windows 用 .ico，Linux 用 .png（避免任务栏空白）----
#ifdef Q_OS_WIN
    a.setWindowIcon(QIcon(":/ofdreader.ico"));
#else
    a.setWindowIcon(QIcon(":/ofdreader.png"));   // 资源文件里另放一份 256×256 png
#endif

    MainWindow w;
    w.show();

    if (argc > 1)
        {
            QStringList filePaths;
            for (int i = 1; i < argc; ++i) {
                const QString filePath = QString::fromLocal8Bit(argv[i]);
                if (QFileInfo::exists(filePath))
                    filePaths.append(filePath);
                else
                    qWarning("File not found: %s", qPrintable(filePath));
            }
            if (!filePaths.isEmpty())
                w.openPaths(filePaths);   // ★ 改为调用 openPaths
        }
    return a.exec();
}
