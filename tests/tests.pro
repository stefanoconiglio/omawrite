QT += core gui quick testlib
CONFIG += testcase c++17
TEMPLATE = app
TARGET = tst_omawrite

INCLUDEPATH += ../src
SOURCES += \
    tst_omawrite.cpp \
    ../src/backend.cpp \
    ../src/markdownhighlighter.cpp \
    ../src/mathoverlay.cpp \
    ../src/mathrenderer.cpp \
    ../src/tablerender.cpp
HEADERS += \
    ../src/backend.h \
    ../src/markdownhighlighter.h \
    ../src/mathoverlay.h \
    ../src/mathrenderer.h \
    ../src/tablerender.h
RESOURCES += ../src/mathjax.qrc

QT += widgets printsupport quickcontrols2 quickdialogs2 dbus svg
