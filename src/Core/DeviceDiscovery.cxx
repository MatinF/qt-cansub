#include "DeviceDiscovery.hxx"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QMutex>
#include <QSet>
#include <QThread>
#include <QTimer>
#include <QWaitCondition>

#include <memory>

#include <qmdnsengine/browser.h>
#include <qmdnsengine/dns.h>
#include <qmdnsengine/message.h>
#include <qmdnsengine/query.h>
#include <qmdnsengine/server.h>
#include <qmdnsengine/service.h>

#include "cansub/cansub_ffi.h"

#include "CANsub.hxx"
#include "Logging.hxx"

namespace CANsubQt
{

/* mDNS service type of the CANsub */
static char const *const serviceType = "_cansub._tcp.local.";

/* Duration of a browse window, and interval of its repeated queries */
static constexpr int discoveryDurationMs = 2000;
static constexpr int discoveryQueryIntervalMs = 500;

/* How long a call without recent results waits for the answers to a new browse window. RFC 6762 (section 6) lets an
 * mDNS responder delay its answer to a shared record by up to 120 ms. The CANsub answers within about 20 ms of the
 * start of a window, including the setup of its server. */
static constexpr int discoveryFirstWaitMs = 150;

/* Age after which the results of a complete browse window are not returned any more */
static constexpr int discoveryStaleAfterMs = 10000;

/* How long the application teardown waits for the browse thread to stop */
static constexpr int discoveryStopTimeoutMs = 2000;

DiscoveredService evaluateService(QMdnsEngine::Service const &service)
{
    DiscoveredService result;
    result.hostname = service.hostname();

    auto const attributes = service.attributes();

    auto const api = attributes.constFind("api");
    if (api == attributes.constEnd())
    {
        result.rejectReason = QStringLiteral("No \"api\" TXT record");
        return result;
    }

    /* The TXT record carries the unquoted 5-byte form, e.g. 05.00 */
    QByteArray const &apiVersion = api.value();
    if (cansub_api_version_check(apiVersion.constData(), static_cast<size_t>(apiVersion.size()), nullptr) !=
        CANSUB_RESULT_OK)
    {
        result.rejectReason = QStringLiteral("Unsupported API version \"%1\"").arg(QString::fromUtf8(apiVersion));
        return result;
    }

    auto const channels = attributes.constFind("channels");
    if (channels == attributes.constEnd())
    {
        result.rejectReason = QStringLiteral("No \"channels\" TXT record");
        return result;
    }

    bool ok = false;
    int const numberOfChannels = channels.value().toInt(&ok);
    if (!ok || ((numberOfChannels != 1) && (numberOfChannels != 2) && (numberOfChannels != 4)))
    {
        result.rejectReason =
            QStringLiteral("Unsupported number of channels \"%1\"").arg(QString::fromUtf8(channels.value()));
        return result;
    }

    result.channels = numberOfChannels;
    return result;
}

QList<QCanBusDeviceInfo> listDevices(DiscoveredServices const &services)
{
    QList<QCanBusDeviceInfo> devices;
    QSet<QByteArray> deviceIds;
    for (auto it = services.constBegin(); it != services.constEnd(); ++it)
    {
        DiscoveredService const &service = it.value();
        if (!service.rejectReason.isEmpty())
        {
            continue;
        }

        QByteArray const deviceId = service.hostname.left(8);
        if (deviceIds.contains(deviceId))
        {
            continue;
        }
        deviceIds.insert(deviceId);

        for (int channel = 1; channel <= service.channels; ++channel)
        {
            devices.append(CANsub::createInfo(QString::fromUtf8(service.hostname), channel));
        }
    }
    return devices;
}

DiscoveryCache::DiscoveryCache(Timing timing) :
    timing(timing)
{
}

bool DiscoveryCache::startWindow(qint64 now)
{
    if (running)
    {
        return false;
    }
    running = true;
    windowStart = now;
    current.clear();
    return true;
}

void DiscoveryCache::serviceFound(QByteArray const &name, DiscoveredService const &service)
{
    if (running)
    {
        current.insert(name, service);
    }
}

void DiscoveryCache::serviceRemoved(QByteArray const &name)
{
    current.remove(name);
}

void DiscoveryCache::windowEnded(qint64 now)
{
    if (!running)
    {
        return;
    }
    running = false;
    complete = current;
    current.clear();
    haveComplete = true;
    completeEnd = now;
}

void DiscoveryCache::abortWindow()
{
    running = false;
    current.clear();
}

bool DiscoveryCache::haveFreshComplete(qint64 now) const
{
    return haveComplete && ((now - completeEnd) <= timing.staleAfterMs);
}

qint64 DiscoveryCache::waitUntil(qint64 now) const
{
    if (!running || haveFreshComplete(now))
    {
        return now;
    }
    return qMax(now, windowStart + timing.firstWaitMs);
}

DiscoveredServices DiscoveryCache::services(qint64 now) const
{
    DiscoveredServices result;
    if (haveFreshComplete(now))
    {
        result = complete;
    }
    if (running)
    {
        for (auto it = current.constBegin(); it != current.constEnd(); ++it)
        {
            result.insert(it.key(), it.value());
        }
    }
    return result;
}

namespace
{

class Browsing;

/**
 * The state shared by the callers of discoverDevices() and the browse thread. Created on first use and never
 * destroyed, so a late QObject::destroyed() of the application still finds it.
 */
struct Discovery
{
    QMutex mutex;

    /* Woken when a window ends and when the browse thread stops */
    QWaitCondition changed;

    /* Clock of the cache */
    QElapsedTimer clock;

    /* Guarded by mutex from here on */
    DiscoveryCache cache{{discoveryFirstWaitMs, discoveryStaleAfterMs}};

    /* The browse thread, nullptr if it does not run */
    QThread *thread = nullptr;

    /* Set by the browse thread while its event loop runs */
    Browsing *browsing = nullptr;

    Discovery()
    {
        clock.start();
    }

    qint64 now() const
    {
        return clock.elapsed();
    }
};

Discovery &discovery()
{
    static Discovery *const instance = new Discovery;
    return *instance;
}

/**
 * Runs the browse windows, in the browse thread. Each window uses its own server, which joins the mDNS group on the
 * interfaces present when it starts, e.g. the USB CDC-NCM link of a freshly plugged CANsub, and sends on each of them.
 */
class Browsing : public QObject
{
public:
    void startWindow()
    {
        if (window)
        {
            return;
        }
        window = std::make_unique<Window>();
        Window *const w = window.get();

        /* The browser emits serviceAdded as soon as the PTR and SRV records are known. If the TXT record arrives in
         * a later message, the attributes are missing at that point and only delivered with serviceUpdated. */
        auto const onService = [](QMdnsEngine::Service const &service)
        {
            DiscoveredService const evaluated = evaluateService(service);
            Discovery &d = discovery();
            QMutexLocker locker(&d.mutex);
            d.cache.serviceFound(service.name(), evaluated);
        };
        connect(&w->browser, &QMdnsEngine::Browser::serviceAdded, this, onService);
        connect(&w->browser, &QMdnsEngine::Browser::serviceUpdated, this, onService);
        connect(&w->browser, &QMdnsEngine::Browser::serviceRemoved, this,
                [](QMdnsEngine::Service const &service)
                {
                    Discovery &d = discovery();
                    QMutexLocker locker(&d.mutex);
                    d.cache.serviceRemoved(service.name());
                });

        /* The browser only re-sends its query after 60 s, far outside this window, and its initial query may be lost
         * before the multicast filter of a freshly appeared interface is programmed (on USB CDC-NCM this is an
         * asynchronous control transfer to the adapter). Re-query to cover this and plain UDP loss. These queries
         * carry no known-answer section, so devices whose records are already cached still respond. */
        QMdnsEngine::Query ptrQuery;
        ptrQuery.setName(serviceType);
        ptrQuery.setType(QMdnsEngine::PTR);
        QMdnsEngine::Message queryMessage;
        queryMessage.addQuery(ptrQuery);
        connect(&w->requery, &QTimer::timeout, this,
                [w, queryMessage]()
                {
                    w->server.sendMessageToAll(queryMessage);
                });
        w->requery.start(discoveryQueryIntervalMs);

        /* Queued, so the timer is not destroyed while it emits */
        w->deadline.setSingleShot(true);
        connect(&w->deadline, &QTimer::timeout, this, &Browsing::endWindow, Qt::QueuedConnection);
        w->deadline.start(discoveryDurationMs);
    }

private:
    /* Members are destroyed in reverse order: the timers and the browser before the server */
    struct Window
    {
        QMdnsEngine::Server server;
        QMdnsEngine::Browser browser{&server, serviceType};
        QTimer requery;
        QTimer deadline;
    };

    void endWindow()
    {
        window.reset();

        Discovery &d = discovery();
        QMutexLocker locker(&d.mutex);
        DiscoveredServices const &services = d.cache.currentServices();
        for (auto it = services.constBegin(); it != services.constEnd(); ++it)
        {
            if (!it.value().rejectReason.isEmpty())
            {
                qCInfo(lcCansub) << "Ignoring CANsub service" << it.key() << "on" << it.value().hostname << "-"
                                 << it.value().rejectReason;
            }
        }
        d.cache.windowEnded(d.now());
        d.changed.wakeAll();
    }

    std::unique_ptr<Window> window;
};

/* Post a window start to the browse thread. With the mutex locked. */
void requestWindow(Discovery &d)
{
    Browsing *const browsing = d.browsing;
    if (browsing != nullptr)
    {
        QMetaObject::invokeMethod(
            browsing,
            [browsing]()
            {
                browsing->startWindow();
            },
            Qt::QueuedConnection);
    }
    /* Otherwise the thread starts the requested window once its event loop is ready, see BrowseThread::run() */
}

class BrowseThread : public QThread
{
protected:
    void run() override
    {
        Discovery &d = discovery();
        {
            /* All mDNS objects are created and destroyed in this thread */
            Browsing browsing;
            {
                QMutexLocker locker(&d.mutex);
                d.browsing = &browsing;
                if (d.cache.windowRunning())
                {
                    requestWindow(d);
                }
            }

            exec();

            QMutexLocker locker(&d.mutex);
            d.browsing = nullptr;
        }
    }
};

/* Stop the browse thread, if it runs. Wakes all callers waiting for results. */
void stopDiscovery()
{
    Discovery &d = discovery();
    QThread *thread = nullptr;
    {
        QMutexLocker locker(&d.mutex);
        thread = d.thread;
        d.thread = nullptr;
        d.cache.abortWindow();
        d.changed.wakeAll();
    }
    if (thread == nullptr)
    {
        return;
    }

    thread->quit();
    if (thread->wait(QDeadlineTimer(discoveryStopTimeoutMs)))
    {
        delete thread;
    }
    else
    {
        /* Deleting a running QThread aborts the process. Leave it to the operating system. */
        qCWarning(lcCansub) << "CANsub device discovery did not stop within" << discoveryStopTimeoutMs << "ms";
    }
}

/* Start the browse thread for the application. With the mutex locked. */
void startDiscovery(Discovery &d, QCoreApplication *app)
{
    /* Stopped at the very end of the application teardown, after the global thread pool is done. The QObject part of
     * the application object emits destroyed() in the thread destroying it. A caller that is still waiting in
     * discoverDevices() at that point is woken. */
    QObject::connect(app, &QObject::destroyed, &stopDiscovery);

    d.thread = new BrowseThread;
    d.thread->setObjectName(QStringLiteral("CANsub discovery"));
    d.thread->start();
}

#ifndef Q_OS_WIN
/* Stops the browse thread when the process exits without destroying the QCoreApplication, before the Qt globals are
 * destroyed. On Windows, the other threads are already terminated at this point. */
struct ExitGuard
{
    ~ExitGuard()
    {
        stopDiscovery();
    }
};
ExitGuard exitGuard;
#endif

} // namespace

QList<QCanBusDeviceInfo> discoverDevices(QString *errorMessage)
{
    Discovery &d = discovery();
    DiscoveredServices services;
    {
        QMutexLocker locker(&d.mutex);

        /* Once the application teardown has started, instance() is nullptr. Fail at once from then on, e.g. so a
         * thread pool task that lists devices in a loop ends, and never start a thread that the QObject::destroyed()
         * connection could no longer stop. */
        QCoreApplication *const app = QCoreApplication::instance();
        if ((app == nullptr) || QCoreApplication::closingDown())
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = CANsub::tr("CANsub device discovery needs a QCoreApplication.");
            }
            return {};
        }
        if (d.thread == nullptr)
        {
            startDiscovery(d, app);
        }

        qint64 now = d.now();
        if (d.cache.startWindow(now))
        {
            requestWindow(d);
        }

        /* Wait for the answers to a new window if there are no recent results. Ends early if the thread stops. */
        qint64 until = d.cache.waitUntil(now);
        while ((d.thread != nullptr) && (now < until))
        {
            d.changed.wait(&d.mutex, QDeadlineTimer(until - now));
            now = d.now();
            until = d.cache.waitUntil(now);
        }

        services = d.cache.services(now);
    }

    if (errorMessage != nullptr)
    {
        *errorMessage = QString();
    }
    return listDevices(services);
}

} // namespace CANsubQt
