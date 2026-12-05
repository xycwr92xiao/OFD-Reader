QT       += core gui widgets printsupport

greaterThan(QT_MAJOR_VERSION, 4): QT += widgets

CONFIG += c++11

# You can make your code fail to compile if it uses deprecated APIs.
# In order to do so, uncomment the following line.
#DEFINES += QT_DISABLE_DEPRECATED_BEFORE=0x060000    # disables all the APIs deprecated before Qt 6.0.0

SOURCES += \
    main.cpp \
    mainwindow.cpp \
    img2pdf.cpp \
    ofdmerge.cpp

HEADERS += \
    mainwindow.h \
    img2pdf.h \
    ofdmerge.h

FORMS += \
    mainwindow.ui \
    img2pdf.ui \
    ofdmerge.ui

RESOURCES += res.qrc
# ================= 关键修改：添加头文件搜索路径 =================
INCLUDEPATH += $$PWD/include
INCLUDEPATH += $$PWD/include/xilou_public
INCLUDEPATH += $$PWD/include/public
# ================================================================

unix:!macx {
    # 1. 指定动态库所在目录
    LIBS += -L$$PWD/lib

    # 2. 链接 PDFium 主库 (会自动拉起 libv8.so 等依赖)
    LIBS += -lpdfium

    # 3. 链接项目自身直接调用的第三方库
    LIBS += -lfreeimage
    
    # 4. 链接系统基础库 (如果编译时提示缺符号，可以保留)
    LIBS += -lfontconfig -lfreetype -lz -lpng -ljpeg -ltiff -llcms2 -lharfbuzz
    LIBS += -lpthread -ldl -lrt -lm -latomic

    # 5. 输出目录
    DESTDIR = $$PWD/out/linux

    # 6. 极其重要：让可执行文件在运行时，优先去它自己所在的目录找 .so
    QMAKE_RPATHDIR += $ORIGIN
}