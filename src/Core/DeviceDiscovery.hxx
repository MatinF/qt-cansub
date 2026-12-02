#ifndef CANSUB_QT_DEVICE_DISCOVERY_HXX
#define CANSUB_QT_DEVICE_DISCOVERY_HXX

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <QtGlobal>
#include <QtSerialBus/QCanBusDeviceInfo>

namespace QMdnsEngine
{
class Service;
}

namespace CANsubQt
{

/** A CANsub service found with mDNS. */
struct DiscoveredService
{
    /** mDNS hostname of the device, e.g. "aabbccdd-usb.local." */
    QByteArray hostname;
    /** Number of CAN channels. Only set if the service is accepted. */
    int channels = 0;
    /** Why the service is not listed, empty if it is accepted. Only logged. */
    QString rejectReason;
};

/** Services by their mDNS service name. */
using DiscoveredServices = QMap<QByteArray, DiscoveredService>;

/**
 * Check a CANsub service: Its "api" TXT record must name an API version this library supports, and its "channels"
 * TXT record must be 1, 2 or 4.
 */
DiscoveredService evaluateService(QMdnsEngine::Service const &service);

/**
 * The devices for QCanBusFactory::availableDevices(). Each device with an accepted service is listed once (by device
 * ID, e.g. when it is reachable over both USB and Ethernet), with one entry per channel from CANsub::createInfo().
 */
QList<QCanBusDeviceInfo> listDevices(DiscoveredServices const &services);

/**
 * The results of the background browse windows, and when a call to discoverDevices() has to wait for them. Not
 * thread-safe, and without a clock of its own: Every time is a monotonic time in ms, passed in by the caller.
 *
 * A call starts a browse window unless one is running. It returns the services of the running window plus those of
 * the last complete window, if that ended at most staleAfterMs ago. Without such a complete window, the results of
 * the running window are only waited for until firstWaitMs after it was started. A device that is removed therefore
 * drops out once a window without it has completed, or when the last window with it is older than staleAfterMs.
 */
class DiscoveryCache
{
public:
    struct Timing
    {
        /** How long a call without recent results waits for the running window */
        int firstWaitMs = 0;
        /** Age after which the results of a complete window are no longer returned */
        int staleAfterMs = 0;
    };

    explicit DiscoveryCache(Timing timing);

    /** Mark a window as started, unless one is running. Returns true if the caller has to start the window. */
    bool startWindow(qint64 now);

    /** A service of the running window was found or updated. */
    void serviceFound(QByteArray const &name, DiscoveredService const &service);

    /** A service of the running window was removed. */
    void serviceRemoved(QByteArray const &name);

    /** The running window ended. Its services replace those of the last complete window. */
    void windowEnded(qint64 now);

    /** Forget the running window without completing it, e.g. when its thread stops. */
    void abortWindow();

    /** The time until which a call at the time now has to wait for results, now if it does not have to wait. */
    qint64 waitUntil(qint64 now) const;

    /** The services to list at the time now. Those of the running window take precedence. */
    DiscoveredServices services(qint64 now) const;

    bool windowRunning() const
    {
        return running;
    }

    /** The services of the running window, e.g. to log the rejected ones when it ends. */
    DiscoveredServices const &currentServices() const
    {
        return current;
    }

private:
    bool haveFreshComplete(qint64 now) const;

    Timing timing;

    bool running = false;
    qint64 windowStart = 0;
    DiscoveredServices current;

    bool haveComplete = false;
    qint64 completeEnd = 0;
    DiscoveredServices complete;
};

/**
 * Discover CANsub devices with mDNS, for QCanBusFactory::availableDevices().
 *
 * The mDNS browse runs in a thread of its own, so this works from any thread and does not run an event loop. Each call
 * starts a browse window of about 2 s in the background, unless one is running, and returns the devices found so far
 * (see DiscoveryCache): At once if a window completed in the last 10 s, otherwise after waiting up to 150 ms for the
 * answers to the new window. The browse thread is stopped when the QCoreApplication is destroyed. Any call still
 * waiting returns at that point, and later calls return an empty list with an error until a new QCoreApplication
 * exists.
 *
 * @param[out] errorMessage If not NULL, set to a translated reason on failure, and to an empty string otherwise.
 * @return The devices found, empty on failure.
 */
QList<QCanBusDeviceInfo> discoverDevices(QString *errorMessage);

} // namespace CANsubQt

#endif // CANSUB_QT_DEVICE_DISCOVERY_HXX
