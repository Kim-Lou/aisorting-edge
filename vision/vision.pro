QT += core gui
CONFIG += console c++14 link_pkgconfig
CONFIG -= app_bundle
TARGET = sorting_vision
ROOT = $$PWD/..
SRC = $$PWD/src
INCLUDEPATH += $$SRC $$ROOT/third_party/mvs-sdk/include
PKGCONFIG += opencv4
LIBS += -L$$ROOT/third_party/mvs-sdk/lib/aarch64 -lMvCameraControl -lrknnrt
SOURCES += $$PWD/preview.cpp $$SRC/config/runtime_config.cpp $$SRC/infra/logger.cpp
HEADERS += $$SRC/pipeline/tracker_worker.h
UNITS = tracker_worker camera_worker yolo_worker yolo_session pipeline_clock postprocess_ex
for(unit, UNITS) {
    SOURCES += $$SRC/pipeline/$${unit}.cpp
}
HEADERS += $$SRC/pipeline/camera_worker.h $$SRC/pipeline/yolo_worker.h

DEFINES += AI_SORTING_VISION_PREVIEW
