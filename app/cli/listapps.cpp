#include "listapps.h"

#include "backend/boxartmanager.h"
#include "backend/computermanager.h"
#include "backend/computerseeker.h"
#include "backend/networkbuffers.h"
#include "backend/pyrowavecalibrator.h"
#include "settings/streamingpreferences.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QBuffer>

#include <exception>
#include <stdio.h>

#define COMPUTER_SEEK_TIMEOUT 30000

namespace CliListApps
{

enum State {
    StateInit,
    StateSeekComputer,
    StateListApps,
    StateFailure,
};

class Event
{
public:
    enum Type {
        ComputerFound,
        ComputerSeekTimedout,
        Executed,
    };

    Event(Type type)
        : type(type), computerManager(nullptr), computer(nullptr) {}

    Type type;
    ComputerManager *computerManager;
    NvComputer *computer;
    QString errorMessage;
};

class LauncherPrivate
{
    Q_DECLARE_PUBLIC(Launcher)

public:
    LauncherPrivate(Launcher *q) : q_ptr(q) {}

    void handleEvent(Event event)
    {
        Q_Q(Launcher);
        NvApp app;

        switch (event.type) {
        // Occurs when CLI main calls execute
        case Event::Executed:
            if (m_State == StateInit) {
                m_State = StateSeekComputer;
                m_ComputerManager = event.computerManager;

                m_ComputerSeeker = new ComputerSeeker(m_ComputerManager, m_ComputerName, q);
                q->connect(m_ComputerSeeker, &ComputerSeeker::computerFound,
                           q, &Launcher::onComputerFound);
                q->connect(m_ComputerSeeker, &ComputerSeeker::errorTimeout,
                           q, &Launcher::onComputerSeekTimeout);
                m_ComputerSeeker->start(COMPUTER_SEEK_TIMEOUT);

                m_BoxArtManager = new BoxArtManager(q);

                if (m_Arguments.isVerbose()) {
                    fprintf(stdout, "Establishing connection to PC...\n");
                }
            }
            break;
        // Occurs when computer search timed out
        case Event::ComputerSeekTimedout:
            if (m_State == StateSeekComputer) {
                fprintf(stderr, "%s\n", qPrintable(QString("Failed to connect to %1").arg(m_ComputerName)));

                QCoreApplication::exit(-1);
            }
            break;
        // Occurs when searched computer is found
        case Event::ComputerFound:
            if (m_State == StateSeekComputer) {
                if (event.computer->pairState == NvComputer::PS_PAIRED) {
                    m_State = StateListApps;
                    m_Computer = event.computer;
                    if (!m_Arguments.networkAction().isEmpty()) {
                        runNetworkTool();
                        break;
                    }

                    if (m_Arguments.isVerbose()) {
                        fprintf(stdout, "Loading app list...\n");
                    }

                    // To avoid race conditions where ComputerSeeker stops async polling, but
                    // ComputerManager is yet to update the app list, we will explicitly fetch the latest app list.
                    // Otherwise, it becomes complicated as we would have to guess whether ComputerManager
                    // would emit 1 signal (the list did not change) or 2 signals (indicating that the list has changed)
                    try {
                        NvHTTP http{m_Computer};

                        const auto appList = http.getAppList();
                        if (m_Arguments.artworkId() != 0) {
                            const int id = m_Arguments.artworkId();
                            bool advertised = false;
                            for (const auto& candidate : appList) if (candidate.id == id) advertised = true;
                            if (!advertised) throw std::runtime_error("Application is no longer advertised");
                            const QImage image = http.getBoxArt(id).scaled(300, 450, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                            QByteArray bytes;
                            QBuffer buffer(&bytes);
                            buffer.open(QIODevice::WriteOnly);
                            const bool hasImage = !image.isNull() && image.save(&buffer, "PNG");
                            const QJsonObject result{{"schema", 1}, {"hostUuid", m_Computer->uuid}, {"appId", id},
                                {"image", hasImage ? "data:image/png;base64," + QString::fromLatin1(bytes.toBase64()) : QString()}};
                            fprintf(stdout, "%s\n", QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
                        }
                        else if (m_Arguments.isPrintJSON()) {
                            printAppsJSON(appList);
                        }
                        else if (m_Arguments.isPrintCSV()) {
                            printAppsCSV(appList);
                        }
                        else {
                            printApps(appList);
                        }

                        QCoreApplication::exit(0);
                    } catch (std::exception& exception) {
                        fprintf(stderr, "%s\n", exception.what());
                        QCoreApplication::exit(1);
                    }
                } else {
                    m_State = StateFailure;
                    fprintf(stderr, "%s\n", qPrintable(QObject::tr("Computer %1 has not been paired. "
                                            "Please open Moonlight to pair before retrieving games list.")
                                            .arg(event.computer->name)));

                    QCoreApplication::exit(-1);
                }
            }
            break;
        }
    }

    void runNetworkTool()
    {
        Q_Q(Launcher);
        const QString action = m_Arguments.networkAction();
        auto output = [this, action](QJsonObject result) {
            result["schema"] = 1;
            result["hostUuid"] = m_Computer->uuid;
            result["action"] = action;
            fprintf(stdout, "%s\n", QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
            QCoreApplication::exit(0);
        };
        if (action == "calibrate") {
            auto calibrator = new PyroWaveCalibrator(q);
            q->connect(calibrator, &PyroWaveCalibrator::changed, q, [calibrator, output] {
                if (!calibrator->running()) output({{"ok", calibrator->ceilingKbps() > 0},
                    {"message", calibrator->message()}, {"ceilingKbps", calibrator->ceilingKbps()}});
            });
            calibrator->start(m_ComputerManager, m_Computer->uuid);
            return;
        }
        auto buffers = new NetworkBuffers(q);
        buffers->setPacketSize(StreamingPreferences::get()->packetSize);
        buffers->setHost(m_Computer->activeAddress.address());
        auto snapshot = [buffers]() -> QJsonObject {
            return {{"ok", true}, {"needsFix", buffers->needsFix()}, {"canApply", buffers->canApply()},
                {"currentKb", buffers->currentKb()}, {"recommendedMb", buffers->recommendedMb()},
                {"problem", buffers->problemText()}, {"fixDescription", buffers->fixDescription()},
                {"manualCommand", buffers->manualCommand()}, {"message", buffers->message()}};
        };
        if (action == "check") { output(snapshot()); return; }
        q->connect(buffers, &NetworkBuffers::changed, q, [buffers, output, snapshot] {
            if (!buffers->busy()) output(snapshot());
        });
        buffers->apply();
        if (!buffers->busy()) output(snapshot());
    }

    void printApps(QVector<NvApp> apps) {
        for (int i = 0; i < apps.length(); i++) {
            fprintf(stdout, "%s\n", qPrintable(apps[i].name));
        }
    }

    void printAppsCSV(QVector<NvApp> apps) {
        fprintf(stdout, "Name, ID, HDR Support, App Collection Game, Hidden, Direct Launch, Boxart URL\n");
        for (int i = 0; i < apps.length(); i++) {
            printAppCSV(apps[i]);
        }
    }

    // Machine-readable listing for integrations such as PyroDeck. The schema
    // number changes only on incompatible changes; consumers ignore unknown keys.
    // "sources" holds the launcher identities a Pyroshine host reports
    // ("steam:892970"); it is empty for other hosts and for manual entries.
    void printAppsJSON(const QVector<NvApp>& apps) const
    {
        QJsonArray jsonApps;
        for (const NvApp& app : apps) {
            QJsonObject jsonApp;
            jsonApp["name"] = app.name;
            jsonApp["id"] = app.id;
            jsonApp["hdrSupported"] = app.hdrSupported;
            jsonApp["hidden"] = app.hidden;
            jsonApp["sources"] = QJsonArray::fromStringList(app.pyroshineSources);
            jsonApps.append(jsonApp);
        }

        QJsonObject host;
        host["name"] = m_Computer->name;
        host["uuid"] = m_Computer->uuid;

        QJsonObject root;
        root["schema"] = 1;
        root["host"] = host;
        root["apps"] = jsonApps;
        fprintf(stdout, "%s\n", QJsonDocument(root).toJson(QJsonDocument::Compact).constData());
    }

    void printAppCSV(NvApp app) const
    {
        fprintf(stdout, "\"%s\",%d,%s,%s,%s,%s,\"%s\"\n", qPrintable(app.name),
                                                          app.id,
                                                          app.hdrSupported ? "true" : "false",
                                                          app.isAppCollectorGame ? "true" : "false",
                                                          app.hidden ? "true" : "false",
                                                          app.directLaunch ? "true" : "false",
                                                          qPrintable(m_BoxArtManager->loadBoxArt(m_Computer, app).toDisplayString()));
    }

    Launcher *q_ptr;
    ComputerManager *m_ComputerManager;
    QString m_ComputerName;
    ComputerSeeker *m_ComputerSeeker;
    BoxArtManager *m_BoxArtManager;
    NvComputer *m_Computer;
    State m_State;
    ListCommandLineParser m_Arguments;
};

Launcher::Launcher(QString computer, ListCommandLineParser arguments, QObject *parent)
    : QObject(parent),
      m_DPtr(new LauncherPrivate(this))
{
    Q_D(Launcher);
    d->m_ComputerName = computer;
    d->m_State = StateInit;
    d->m_Arguments = arguments;
}

Launcher::~Launcher()
{
}

void Launcher::execute(ComputerManager *manager)
{
    Q_D(Launcher);
    Event event(Event::Executed);
    event.computerManager = manager;
    d->handleEvent(event);
}

bool Launcher::isExecuted() const
{
    Q_D(const Launcher);
    return d->m_State != StateInit;
}

void Launcher::onComputerFound(NvComputer *computer)
{
    Q_D(Launcher);
    Event event(Event::ComputerFound);
    event.computer = computer;
    d->handleEvent(event);
}

void Launcher::onComputerSeekTimeout()
{
    Q_D(Launcher);
    Event event(Event::ComputerSeekTimedout);
    d->handleEvent(event);
}

}
