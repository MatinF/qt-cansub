#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <QThreadPool>
#include <QtTest>

#include <atomic>
#include <memory>

#include <qmdnsengine/service.h>

#include "DeviceDiscovery.hxx"

using namespace CANsubQt;

namespace
{

QMdnsEngine::Service makeService(QByteArray const &hostname, QMap<QByteArray, QByteArray> const &attributes)
{
    QMdnsEngine::Service service;
    service.setName(hostname.left(8));
    service.setType("_cansub._tcp.local.");
    service.setHostname(hostname);
    service.setPort(443);
    service.setAttributes(attributes);
    return service;
}

DiscoveredService accepted(QByteArray const &hostname, int channels)
{
    DiscoveredService service;
    service.hostname = hostname;
    service.channels = channels;
    return service;
}

QStringList names(QList<QCanBusDeviceInfo> const &devices)
{
    QStringList result;
    for (QCanBusDeviceInfo const &device : devices)
    {
        result.append(device.name());
    }
    return result;
}

/* Timing of the DiscoveryCache tests */
constexpr int firstWaitMs = 150;
constexpr int staleAfterMs = 10000;
constexpr int windowMs = 2000;

/* Upper bound for a call that should not wait, generous for loaded CI machines */
constexpr int noWaitMs = 100;

/* Upper bound for a call that waits for a new window, the wait of 150 ms plus generous slack */
constexpr int firstCallMs = 1000;

} // namespace

class DeviceDiscoveryTest : public QObject
{
    Q_OBJECT

private slots:
    void evaluateServiceAccepts();
    void evaluateServiceRejects_data();
    void evaluateServiceRejects();

    void listDevicesOncePerDevice();

    void cacheFirstCallWaitsForNewWindow();
    void cacheReturnsRecentResultsAtOnce();
    void cacheRunningWindowTakesPrecedence();
    void cacheRemovedDeviceDropsOut();
    void cacheStaleResultsAreDropped();
    void cacheAbortedWindow();

    void discoverWithoutApplication();
    void discoverDoesNotBlock();
    void discoverFromWorkerThreads();
    void teardownWithCallsInFlight();
};

void DeviceDiscoveryTest::evaluateServiceAccepts()
{
    auto const result =
        evaluateService(makeService("aabbccdd-eth.local.", {{"api", "05.00"}, {"channels", "4"}}));
    QVERIFY(result.rejectReason.isEmpty());
    QCOMPARE(result.channels, 4);
    QCOMPARE(result.hostname, QByteArray("aabbccdd-eth.local."));
}

void DeviceDiscoveryTest::evaluateServiceRejects_data()
{
    QTest::addColumn<QByteArray>("api");
    QTest::addColumn<QByteArray>("channels");

    QTest::newRow("no api") << QByteArray() << QByteArray("2");
    QTest::newRow("unsupported api") << QByteArray("99.00") << QByteArray("2");
    QTest::newRow("quoted api") << QByteArray("\"05.00\" ") << QByteArray("2");
    QTest::newRow("no channels") << QByteArray("05.00") << QByteArray();
    QTest::newRow("3 channels") << QByteArray("05.00") << QByteArray("3");
    QTest::newRow("channels not a number") << QByteArray("05.00") << QByteArray("two");
}

void DeviceDiscoveryTest::evaluateServiceRejects()
{
    QFETCH(QByteArray, api);
    QFETCH(QByteArray, channels);

    QMap<QByteArray, QByteArray> attributes;
    if (!api.isNull())
    {
        attributes.insert("api", api);
    }
    if (!channels.isNull())
    {
        attributes.insert("channels", channels);
    }

    auto const result = evaluateService(makeService("aabbccdd-eth.local.", attributes));
    QVERIFY(!result.rejectReason.isEmpty());
}

void DeviceDiscoveryTest::listDevicesOncePerDevice()
{
    DiscoveredServices services;
    services.insert("aabbccdd-eth", accepted("aabbccdd-eth.local.", 2));
    services.insert("aabbccdd-usb", accepted("aabbccdd-usb.local.", 2));
    services.insert("11223344-usb", accepted("11223344-usb.local.", 1));
    DiscoveredService rejected;
    rejected.hostname = "55667788-eth.local.";
    rejected.rejectReason = QStringLiteral("Unsupported API version");
    services.insert("55667788-eth", rejected);

    auto const devices = listDevices(services);
    QCOMPARE(names(devices), (QStringList{QStringLiteral("11223344-usb.local@1"), QStringLiteral("aabbccdd-eth.local@1"),
                                          QStringLiteral("aabbccdd-eth.local@2")}));
    QCOMPARE(devices.at(1).serialNumber(), QStringLiteral("aabbccdd"));
    QCOMPARE(devices.at(2).channel(), 2);
}

void DeviceDiscoveryTest::cacheFirstCallWaitsForNewWindow()
{
    DiscoveryCache cache({firstWaitMs, staleAfterMs});
    QCOMPARE(cache.waitUntil(1000), 1000);

    QVERIFY(cache.startWindow(1000));
    QVERIFY(!cache.startWindow(1010));
    QCOMPARE(cache.waitUntil(1000), 1000 + firstWaitMs);
    QCOMPARE(cache.waitUntil(1100), 1000 + firstWaitMs);
    QCOMPARE(cache.waitUntil(1200), 1200);

    cache.serviceFound("aabbccdd-eth", accepted("aabbccdd-eth.local.", 2));
    QCOMPARE(cache.services(1200).keys(), (QList<QByteArray>{"aabbccdd-eth"}));

    /* Once the window is complete, nobody waits */
    cache.windowEnded(1000 + windowMs);
    QVERIFY(!cache.windowRunning());
    QVERIFY(cache.startWindow(1000 + windowMs + 10));
    QCOMPARE(cache.waitUntil(1000 + windowMs + 10), 1000 + windowMs + 10);
}

void DeviceDiscoveryTest::cacheReturnsRecentResultsAtOnce()
{
    DiscoveryCache cache({firstWaitMs, staleAfterMs});
    QVERIFY(cache.startWindow(0));
    cache.serviceFound("aabbccdd-eth", accepted("aabbccdd-eth.local.", 2));
    cache.windowEnded(windowMs);

    /* A new window has not found anything yet: The complete window is returned */
    QVERIFY(cache.startWindow(5000));
    QCOMPARE(cache.waitUntil(5000), 5000);
    QCOMPARE(cache.services(5000).keys(), (QList<QByteArray>{"aabbccdd-eth"}));

    /* A device that appears in the new window is added */
    cache.serviceFound("11223344-usb", accepted("11223344-usb.local.", 1));
    QCOMPARE(cache.services(5100).keys(), (QList<QByteArray>{"11223344-usb", "aabbccdd-eth"}));
}

void DeviceDiscoveryTest::cacheRunningWindowTakesPrecedence()
{
    DiscoveryCache cache({firstWaitMs, staleAfterMs});
    QVERIFY(cache.startWindow(0));
    cache.serviceFound("aabbccdd-eth", accepted("aabbccdd-eth.local.", 2));
    cache.windowEnded(windowMs);

    /* E.g. a firmware update changed the API version */
    QVERIFY(cache.startWindow(3000));
    DiscoveredService rejected;
    rejected.hostname = "aabbccdd-eth.local.";
    rejected.rejectReason = QStringLiteral("Unsupported API version");
    cache.serviceFound("aabbccdd-eth", rejected);
    QVERIFY(listDevices(cache.services(3100)).isEmpty());
}

void DeviceDiscoveryTest::cacheRemovedDeviceDropsOut()
{
    DiscoveryCache cache({firstWaitMs, staleAfterMs});
    QVERIFY(cache.startWindow(0));
    cache.serviceFound("aabbccdd-eth", accepted("aabbccdd-eth.local.", 2));
    cache.serviceFound("11223344-usb", accepted("11223344-usb.local.", 1));
    cache.windowEnded(windowMs);

    /* The USB device is unplugged. It is listed until a window without it has completed. */
    QVERIFY(cache.startWindow(3000));
    cache.serviceFound("aabbccdd-eth", accepted("aabbccdd-eth.local.", 2));
    QCOMPARE(cache.services(3500).size(), 2);
    cache.windowEnded(3000 + windowMs);
    QCOMPARE(cache.services(3000 + windowMs).keys(), (QList<QByteArray>{"aabbccdd-eth"}));

    /* A service removed within a window is dropped from it */
    QVERIFY(cache.startWindow(6000));
    cache.serviceFound("11223344-usb", accepted("11223344-usb.local.", 1));
    cache.serviceRemoved("11223344-usb");
    QCOMPARE(cache.services(6100).keys(), (QList<QByteArray>{"aabbccdd-eth"}));
}

void DeviceDiscoveryTest::cacheStaleResultsAreDropped()
{
    DiscoveryCache cache({firstWaitMs, staleAfterMs});
    QVERIFY(cache.startWindow(0));
    cache.serviceFound("aabbccdd-eth", accepted("aabbccdd-eth.local.", 2));
    cache.windowEnded(windowMs);

    qint64 const recent = windowMs + staleAfterMs;
    QCOMPARE(cache.services(recent).size(), 1);

    /* After a pause, a call waits for the answers to the new window instead of listing old results */
    qint64 const later = recent + 1;
    QVERIFY(cache.services(later).isEmpty());
    QVERIFY(cache.startWindow(later));
    QCOMPARE(cache.waitUntil(later), later + firstWaitMs);
    QVERIFY(cache.services(later).isEmpty());
}

void DeviceDiscoveryTest::cacheAbortedWindow()
{
    DiscoveryCache cache({firstWaitMs, staleAfterMs});
    QVERIFY(cache.startWindow(0));
    cache.serviceFound("aabbccdd-eth", accepted("aabbccdd-eth.local.", 2));
    cache.abortWindow();
    QVERIFY(!cache.windowRunning());
    QCOMPARE(cache.waitUntil(50), 50);
    QVERIFY(cache.services(50).isEmpty());

    /* Late results of the aborted window are ignored */
    cache.serviceFound("aabbccdd-eth", accepted("aabbccdd-eth.local.", 2));
    cache.windowEnded(windowMs);
    QVERIFY(cache.services(windowMs).isEmpty());
}

void DeviceDiscoveryTest::discoverWithoutApplication()
{
    QVERIFY(QCoreApplication::instance() == nullptr);
    QString errorMessage;
    QVERIFY(discoverDevices(&errorMessage).isEmpty());
    QVERIFY(!errorMessage.isEmpty());
}

void DeviceDiscoveryTest::discoverDoesNotBlock()
{
    int argc = 1;
    char arg0[] = "DeviceDiscoveryTest";
    char *argv[] = {arg0, nullptr};
    QCoreApplication app(argc, argv);

    /* The main thread never runs an event loop here: The browse runs in its own thread */
    QElapsedTimer timer;
    timer.start();
    QString errorMessage = QStringLiteral("not set");
    discoverDevices(&errorMessage);
    QVERIFY(errorMessage.isEmpty());
    qint64 const first = timer.elapsed();
    QVERIFY2(first < firstCallMs, qPrintable(QStringLiteral("First call took %1 ms").arg(first)));

    for (int i = 0; i < 5; ++i)
    {
        timer.restart();
        discoverDevices(&errorMessage);
        QVERIFY(errorMessage.isEmpty());
        QVERIFY2(timer.elapsed() < noWaitMs, qPrintable(QStringLiteral("Call took %1 ms").arg(timer.elapsed())));
    }
}

void DeviceDiscoveryTest::discoverFromWorkerThreads()
{
    int argc = 1;
    char arg0[] = "DeviceDiscoveryTest";
    char *argv[] = {arg0, nullptr};
    QCoreApplication app(argc, argv);

    std::atomic<int> failures{0};
    std::atomic<qint64> longest{0};
    auto const call = [&failures, &longest]()
    {
        QElapsedTimer timer;
        timer.start();
        QString errorMessage = QStringLiteral("not set");
        discoverDevices(&errorMessage);
        if (!errorMessage.isEmpty())
        {
            ++failures;
        }
        qint64 const elapsed = timer.elapsed();
        qint64 previous = longest.load();
        while ((elapsed > previous) && !longest.compare_exchange_weak(previous, elapsed))
        {
        }
    };

    /* Concurrent first calls from pool threads and from plain QThreads */
    QThreadPool pool;
    for (int i = 0; i < 4; ++i)
    {
        pool.start(call);
    }
    std::unique_ptr<QThread> thread(QThread::create(call));
    thread->start();

    QVERIFY(pool.waitForDone(5000));
    QVERIFY(thread->wait(5000));
    QCOMPARE(failures.load(), 0);
    QVERIFY2(longest.load() < firstCallMs, qPrintable(QStringLiteral("Longest call took %1 ms").arg(longest.load())));
}

void DeviceDiscoveryTest::teardownWithCallsInFlight()
{
    /* Destroy the application while other threads keep calling discoverDevices(), from the global thread pool (waited
     * for by ~QCoreApplication) and from a plain thread (not waited for). Neither may hang or crash, and discovery
     * works again with a new application. */
    for (int round = 0; round < 3; ++round)
    {
        std::atomic<bool> stop{false};
        std::atomic<int> callsAfterTeardown{0};
        auto const loop = [&stop, &callsAfterTeardown]()
        {
            while (!stop.load())
            {
                QString errorMessage;
                discoverDevices(&errorMessage);
                if (!errorMessage.isEmpty())
                {
                    ++callsAfterTeardown;
                }
                QThread::msleep(1);
            }
        };

        std::unique_ptr<QThread> thread(QThread::create(loop));
        int argc = 1;
        char arg0[] = "DeviceDiscoveryTest";
        char *argv[] = {arg0, nullptr};
        auto app = std::make_unique<QCoreApplication>(argc, argv);

        /* ~QCoreApplication waits for the global thread pool. This task only ends because the calls fail once the
         * teardown has started. */
        QThreadPool::globalInstance()->start(
            []()
            {
                QString errorMessage;
                while (errorMessage.isEmpty())
                {
                    discoverDevices(&errorMessage);
                    QThread::msleep(1);
                }
            });
        thread->start();

        /* Round 0: in the first wait, round 1: in the first window, round 2: after it */
        QThread::msleep(round == 0 ? 20 : (round == 1 ? 500 : 2500));

        QElapsedTimer timer;
        timer.start();
        app.reset();
        qint64 const teardownMs = timer.elapsed();

        /* The plain thread now gets an error instead of devices */
        timer.restart();
        while ((callsAfterTeardown.load() == 0) && (timer.elapsed() < 5000))
        {
            QThread::msleep(1);
        }
        stop = true;
        QVERIFY(thread->wait(5000));
        QVERIFY2(teardownMs < 1000, qPrintable(QStringLiteral("Teardown took %1 ms").arg(teardownMs)));
        QVERIFY(callsAfterTeardown.load() > 0);

        QCoreApplication again(argc, argv);
        QString errorMessage = QStringLiteral("not set");
        discoverDevices(&errorMessage);
        QVERIFY(errorMessage.isEmpty());
    }
}

QTEST_APPLESS_MAIN(DeviceDiscoveryTest)

#include "DeviceDiscoveryTest.moc"
