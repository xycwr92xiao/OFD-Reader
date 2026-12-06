QT       += core gui widgets printsupport

greaterThan(QT_MAJOR_VERSION, 4): QT += widgets

CONFIG   += c++11

#DEFINES += QT_DISABLE_DEPRECATED_BEFORE=0x060000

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

# ---------- 头文件路径（两平台共用，多一个 include 不影响 Windows）----------
INCLUDEPATH += $$PWD/include
INCLUDEPATH += $$PWD/include/xilou_public
INCLUDEPATH += $$PWD/include/public

# ==================== Windows ====================
win32 {
    RC_ICONS = ofdreader.ico
    CONFIG  += debug_and_release
    LIBS += -lz
    CONFIG(debug, debug|release) {
        LIBS   += -L$$PWD/out/debug -lpdfium
        DESTDIR = $$PWD/out/debug
    } else {
        LIBS   += -L$$PWD/out/release -lpdfium
        DESTDIR = $$PWD/out/release
    }
}

# ==================== Linux ====================
unix:!macx {
    LIBS += -L$$PWD/lib
    LIBS += -lpdfium -lfreeimage
    LIBS += -lfontconfig -lfreetype -lz -lpng -ljpeg -ltiff -llcms2 -lharfbuzz
    LIBS += -lpthread -ldl -lrt -lm -latomic

    DESTDIR = $$PWD/out/linux
    QMAKE_RPATHDIR += $ORIGIN
}

# ==================== 部署规则 ====================
qnx: target.path = /tmp/$${TARGET}/bin
else: unix:!android: target.path = /opt/$${TARGET}/bin
!isEmpty(target.path): INSTALLS += target
