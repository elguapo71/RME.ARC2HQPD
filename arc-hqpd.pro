TEMPLATE = app
TARGET = arc-hqpd
QT -= gui
QT += core network
CONFIG += console c++20 link_pkgconfig
PKGCONFIG += botan-3 alsa
HEADERS += ControlInterface.hpp
SOURCES += ControlInterface.cpp ArcMain.cpp
