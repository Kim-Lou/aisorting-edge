#include <QCoreApplication>
#include <QBuffer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <cstdio>
#include "pipeline/tracker_worker.h"
#include "pipeline/camera_worker.h"
#include "pipeline/yolo_worker.h"

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const bool smoke = argc == 3 && app.arguments().at(2) == "--smoke";
    const bool overrideModel = argc == 4 && app.arguments().at(2) == "--model";
    if ((!smoke && !overrideModel && argc != 2) || !QFileInfo::exists(app.arguments().at(1))) return 2;
    auto config = loadRuntimeConfig(app.arguments().at(1));
    if (overrideModel) {
        config.modelPath = app.arguments().at(3);
        const auto table = loadRuntimeConfig(QFileInfo(config.modelPath).absolutePath() + "/robotic-labels.ini");
        if (table.classButtons.size() != 9) return 3;
        config.classButtons = table.classButtons;
    }
    if (!QFileInfo::exists(config.modelPath)) return 3;
    config.drawOverlay = true;
    config.saveRaw = config.saveResult = false;
    CameraWorker camera;
    YoloWorker model;
    TrackerWorker tracker;
    tracker.onSessionStart(config);
    qint64 annotatedAt = -1;
    bool trackingReady = false;
    QVector<DetTrackBinding> bindings;
    QObject::connect(&tracker, &TrackerWorker::frameAnnotationReady, &app,
                     [&](qint64 timestamp, const QVector<DetTrackBinding>& result) { annotatedAt = timestamp; bindings = result; });
    QJsonArray tracks;
    QJsonArray labels;
    int frames = 0;
    QObject::connect(&camera, &CameraWorker::cameraError, &app, [&](const QString& error) {
        std::fprintf(stderr, "%s\n", qPrintable(error));
        QTimer::singleShot(0, &app, [&app]() { app.exit(4); });
    });
    QObject::connect(&camera, &CameraWorker::frameReadySig, &model, &YoloWorker::onFrame);
    QObject::connect(&model, &YoloWorker::frameConsumed, &camera, &CameraWorker::onFrameConsumed, Qt::QueuedConnection);
    QObject::connect(&model, &YoloWorker::detectedFrameReady, &app, [&](const DetectedFrame& frame, QString name, qint64) {
        annotatedAt = -1;
        bindings.clear();
        tracker.onFrameInferred(frame, name, frame.tCaptureMs);
        trackingReady = annotatedAt >= 0 && annotatedAt == frame.tCaptureMs && bindings.size() == frame.objs.size();
        tracks = QJsonArray();
        for (const auto& binding : bindings) {
            if (binding.detIndex < 0 || binding.detIndex >= frame.objs.size()) continue;
            const auto& det = frame.objs[binding.detIndex];
            const auto& box = det.bboxPx;
            const bool touchesEdge = box.y <= config.edgeTolerancePx ||
                box.y + box.height >= frame.imgHeightPx - 1 - config.edgeTolerancePx;
            tracks.append(QJsonObject{{"trackId", binding.trackId}, {"detectionIndex", binding.detIndex},
                {"classId", binding.bestClassId}, {"detectedClassId", det.classId},
                {"captureMs", static_cast<double>(frame.tCaptureMs)}, {"touchesEdge", touchesEdge},
                {"bboxPx", QJsonArray{box.x, box.y, box.width, box.height}},
                {"suppressed", binding.suppressedByGhost || binding.suppressedByBlacklist || binding.firstFrameGhost}});
        }
        labels = QJsonArray();
        for (const auto& object : frame.objs) {
            QString label = QString("ID %1").arg(object.classId);
            for (const auto& entry : config.classButtons)
                if (entry.classId == object.classId) { label = entry.name; break; }
            labels.append(QString("%1 %2%").arg(label).arg(qRound(100 * object.confidence)));
        }
    });
    QObject::connect(&model, &YoloWorker::resultImgReady, &app, [&](const QImage& image) {
        QBuffer jpeg;
        jpeg.open(QIODevice::WriteOnly);
        if (!image.scaled(800, 600, Qt::KeepAspectRatio).save(&jpeg, "JPEG", 78)) return;
        if (smoke) {
            std::fprintf(stdout, "INFERENCE_FRAME %d bytes=%lld labels=%s\n", ++frames,
                         static_cast<long long>(jpeg.size()), QJsonDocument(labels).toJson(QJsonDocument::Compact).constData());
            std::fflush(stdout);
            if (frames >= 3) app.quit();
            return;
        }
        QJsonObject packet{{"jpeg", QString::fromLatin1(jpeg.data().toBase64())}, {"labels", labels}, {"tracks", tracks}, {"trackingReady", trackingReady}};
        const auto line = QJsonDocument(packet).toJson(QJsonDocument::Compact);
        std::fprintf(stdout, "EDGE_FRAME %s\n", line.constData());
        std::fflush(stdout);
    });
    model.sessionStart(config);
    camera.sessionStart(config);
    return app.exec();
}
