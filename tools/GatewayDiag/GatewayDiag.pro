QT += core network
QT -= gui

TARGET = GatewayDiag
TEMPLATE = app
CONFIG += console c++11
CONFIG -= app_bundle

SOURCES += main.cpp

msvc {
    QMAKE_CFLAGS   += /utf-8
    QMAKE_CXXFLAGS += /utf-8
}

# 输出到主程序 release 目录（与 Locke.exe / Qt 运行库一起），不影响主程序工程
DESTDIR = $$PWD/../../release
OBJECTS_DIR = $$PWD/build/obj
MOC_DIR = $$PWD/build/moc
RCC_DIR = $$PWD/build/rcc
UI_DIR = $$PWD/build/ui
