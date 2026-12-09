#include "openvpnconnection.h"

#include <QRegularExpression>

#include <chrono>

#include "makeovpnfile.h"
#include "types/enums.h"
#include "types/global_consts.h"
#include "utils/crashhandler.h"
#include "utils/extraconfig.h"
#include "utils/log/categories.h"
#include "utils/networkingvalidation.h"
#include "utils/utils.h"
#include "utils/ws_assert.h"
#include "version/ws_version.h"

#ifdef Q_OS_WIN
    #include "engine/adapterutils_win.h"
    #include "utils/network_utils/network_utils_win.h"
    #include "utils/winutils.h"
#elif defined (Q_OS_LINUX)
    #include <sys/socket.h>
    #include "engine/helper/helper_posix.h"
    #include "engine/helper/helper_linux.h"
#elif defined (Q_OS_MACOS)
    #include <sys/types.h>
    #include <unistd.h>
    #include "engine/helper/helper_posix.h"
#endif


OpenVPNConnection::OpenVPNConnection(QObject *parent, Helper *helper, types::Protocol protocol, const OpenVpnSessionParams &sessionParams) :
    IConnection(parent, protocol), helper_(helper), sessionParams_(sessionParams),
    bStopThread_(false), connectRetryTimer_(io_context_),
#ifdef Q_OS_WIN
    adapterReadyTimer_(io_context_),
    peerVerifyTimer_(io_context_),
#endif
    currentState_(STATUS_DISCONNECTED),
    isRedirectGatewayObserved_(false), privKeyPassword_("")
{
    capabilities_ = openVpnConnectorCapabilities();

    connect(&killControllerTimer_, &QTimer::timeout, this, &OpenVPNConnection::onKillControllerTimer);

    stunnelManager_ = new StunnelManager(this, helper);
    connect(stunnelManager_, &StunnelManager::stunnelStarted, this, &OpenVPNConnection::onWrapperStarted);

    wstunnelManager_ = new WstunnelManager(this, helper);
    connect(wstunnelManager_, &WstunnelManager::wstunnelStarted, this, &OpenVPNConnection::onWrapperStarted);
}

OpenVPNConnection::~OpenVPNConnection()
{
    wait();
    // Backstop for a connector deleted without teardown(); killProcess is a no-op if nothing was spawned.
    stunnelManager_->killProcess();
    wstunnelManager_->killProcess();
}

void OpenVPNConnection::prepareImpl()
{
    if (descr_.connectionNodeType == CONNECTION_NODE_CUSTOM_CONFIG) {
        isCustomConfig_ = true;
        // Credentials for custom configs arrive through the user-input path when OpenVPN asks for them.
        username_.clear();
        password_.clear();

        config_ = descr_.openVpn.customConfig;
        if (!env_.primaryDnsServer.isEmpty()) {
            MakeOVPNFile::appendDnsOverride(config_, env_.primaryDnsServer);
        }
        emit prepared();
        return;
    }

    isCustomConfig_ = false;
    if (descr_.connectionNodeType == CONNECTION_NODE_STATIC_IPS) {
        username_ = descr_.staticIps.credentials.username();
        password_ = descr_.staticIps.credentials.password();
    } else {
        username_ = sessionParams_.serverCredentials.username();
        password_ = sessionParams_.serverCredentials.password();
    }

    int mss = 0;
    if (!env_.packetSize.isAutomatic) {
        bool advParamsOpenVpnExists = false;
        int openVpnOffset = ExtraConfig::instance().getMtuOffsetOpenVpn(advParamsOpenVpnExists);
        if (!advParamsOpenVpnExists) {
            openVpnOffset = MTU_OFFSET_OPENVPN;
        }

        mss = env_.packetSize.mtu - openVpnOffset;

        if (mss <= 0) {
            mss = 0;
            qCInfo(LOG_PACKET_SIZE) << "Using default MSS - OpenVpn ConnectionManager MSS too low: " << mss;
        } else {
            qCInfo(LOG_PACKET_SIZE) << "OpenVpn connection MSS: " << mss;
        }
    } else {
        qCInfo(LOG_PACKET_SIZE) << "Packet size mode auto - using default MSS (ConnectionManager)";
    }

    uint localPort = 0;
    if (descr_.protocol.isStunnelOrWStunnelProtocol()) {
        if (descr_.protocol == types::Protocol::STUNNEL) {
            localPort = stunnelManager_->getPort();
        } else {
            localPort = wstunnelManager_->getPort();
        }
    }

    MakeOVPNFile makeOVPNFile;
    const bool bOvpnSuccess = makeOVPNFile.generate(
        sessionParams_.ovpnConfig, descr_.ip, descr_.protocol, descr_.port, localPort, mss,
        QString::fromStdString(env_.defaultAdapterInfo.gatewayV4().toString()), descr_.verifyX509name,
        env_.primaryDnsServer, !sessionParams_.amneziawgPreset.isEmpty() || sessionParams_.isAntiCensorship,
        sessionParams_.amneziawgPreset);
    if (!bOvpnSuccess) {
        qCCritical(LOG_CONNECTION) << "Failed create ovpn config";
        emit prepareFailed(ConnectError::kLocalProcessLaunchFailure);
        return;
    }
    config_ = makeOVPNFile.config();

    if (descr_.protocol == types::Protocol::STUNNEL) {
        if (!stunnelManager_->runProcess(descr_.ip, descr_.port,
                                         ExtraConfig::instance().getStealthExtraTLSPadding() || !sessionParams_.amneziawgPreset.isEmpty(),
                                         sessionParams_.customSni)) {
            emit prepareFailed(ConnectError::kLocalProcessLaunchFailure);
        }
        // prepared() is emitted from onWrapperStarted once the wrapper is up.
        return;
    } else if (descr_.protocol == types::Protocol::WSTUNNEL) {
        if (!wstunnelManager_->runProcess(descr_.ip, descr_.port, sessionParams_.customSni)) {
            emit prepareFailed(ConnectError::kLocalProcessLaunchFailure);
        }
        return;
    }

    emit prepared();
}

void OpenVPNConnection::teardown()
{
#ifdef Q_OS_MACOS
    if (isDialed_) {
        helper_->deleteRoute(descr_.ip, 32, QString::fromStdString(env_.defaultAdapterInfo.gatewayV4().toString()));
        isDialed_ = false;
    }
#endif
    stunnelManager_->killProcess();
    wstunnelManager_->killProcess();
}

void OpenVPNConnection::onWrapperStarted()
{
    emit prepared();
}

void OpenVPNConnection::startConnect()
{
    WS_ASSERT(getCurrentState() == STATUS_DISCONNECTED);

    qCDebug(LOG_CONNECTION) << "connectOVPN";

    bStopThread_ = true;
    wait();
    bStopThread_ = false;

    setCurrentState(STATUS_CONNECTING);
    // The connection state (config, credentials, proxy) was populated by prepare().
    isRedirectGatewayObserved_ = false;
    isDialed_ = true;

    stateVariables_.reset();
    connectionAdapterInfo_.clear();
    start(LowPriority);
}

void OpenVPNConnection::startDisconnect()
{
    if (isDisconnected())
    {
        emit disconnected();
    }
    else
    {
        if (!killControllerTimer_.isActive())
        {
            killControllerTimer_.start(KILL_TIMEOUT);
        }

        bStopThread_ = true;
        boost::asio::post(io_context_, boost::bind( &OpenVPNConnection::funcDisconnect, this));
    }
}

bool OpenVPNConnection::isDisconnected() const
{
    return getCurrentState() == STATUS_DISCONNECTED;
}

bool OpenVPNConnection::isAllowFirewallAfterConnectionRuntime() const
{
    return isRedirectGatewayObserved_;
}

void OpenVPNConnection::continueWithUserInput(const UserInputResponse &response)
{
    if (const auto *usernameResponse = std::get_if<UsernameResponse>(&response)) {
        continueWithUsernameAndPassword(usernameResponse->username, usernameResponse->password);
    } else if (const auto *passwordResponse = std::get_if<PasswordResponse>(&response)) {
        continueWithPassword(passwordResponse->password);
    } else if (const auto *privKeyPasswordResponse = std::get_if<PrivKeyPasswordResponse>(&response)) {
        continueWithPrivKeyPassword(privKeyPasswordResponse->password);
    }
    // A response meant for another attempt's connector (e.g. a stale reply answered after a
    // reconnect changed the protocol) is silently ignored.
}

void OpenVPNConnection::continueWithUsernameAndPassword(const QString &username, const QString &password)
{
    username_ = username;
    password_ = password;
    boost::asio::post(io_context_, boost::bind( &OpenVPNConnection::continueWithUsernameImpl, this));
}

void OpenVPNConnection::continueWithPassword(const QString &password)
{
    password_ = password;
    boost::asio::post(io_context_, boost::bind( &OpenVPNConnection::continueWithPasswordImpl, this));
}

void OpenVPNConnection::continueWithPrivKeyPassword(const QString &password)
{
    privKeyPassword_ = password;
    boost::asio::post(io_context_, boost::bind( &OpenVPNConnection::continueWithPrivKeyPasswordImpl, this));
}

void OpenVPNConnection::setCurrentState(CONNECTION_STATUS state)
{
    currentState_ = state;
}

void OpenVPNConnection::setCurrentStateAndEmitDisconnected(OpenVPNConnection::CONNECTION_STATUS state)
{
    if (currentState_.exchange(state) != STATUS_DISCONNECTED) {
        QTimer::singleShot(0, &killControllerTimer_, SLOT(stop()));
        emit disconnected();
    }
}

void OpenVPNConnection::setCurrentStateAndEmitError(OpenVPNConnection::CONNECTION_STATUS state, ConnectError err)
{
    currentState_ = state;
    emit error(err);
}

QString OpenVPNConnection::takeConnectErrorDetail()
{
    QString detail;
    detail.swap(connectErrorDetail_);
    return detail;
}

OpenVPNConnection::CONNECTION_STATUS OpenVPNConnection::getCurrentState() const
{
    return currentState_.load();
}

ConnectError OpenVPNConnection::launchFailureError() const
{
    // A custom config the daemon rejected carries the fatal line. An official config keeps the
    // launch-failure code: the custom-config dialog switches the selected location.
    if (isCustomConfig_ && !connectErrorDetail_.isEmpty()) {
        return ConnectError::kCustomConfigInvalid;
    }
    return ConnectError::kLocalProcessLaunchFailure;
}

bool OpenVPNConnection::runOpenVPN()
{
    QString httpProxy, socksProxy;
    unsigned int httpPort = 0, socksPort = 0;

    // OpenVPN will only allow use of the proxy settings if the protocol is TCP.  Only send them to the helper
    // if they can be used, to avoid it inadvertently applying them to an unsupported protocol.
    // Custom configs and emergency sessions never forward the proxy, even on TCP.
    if (!isCustomConfig_ && !sessionParams_.isEmergencyConnect && descr_.protocol == types::Protocol::OPENVPN_TCP) {
        if (sessionParams_.proxySettings.option() == PROXY_OPTION_HTTP) {
            httpProxy = sessionParams_.proxySettings.address();
            httpPort = sessionParams_.proxySettings.getPort();
        } else if (sessionParams_.proxySettings.option() == PROXY_OPTION_SOCKS) {
            socksProxy = sessionParams_.proxySettings.address();
            socksPort = sessionParams_.proxySettings.getPort();
        } else if (sessionParams_.proxySettings.option() == PROXY_OPTION_AUTODETECT) {
            WS_ASSERT(false);
        }
    }

    qCInfo(LOG_CONNECTION) << "OpenVPN version:" << WS_OPENVPN_VERSION;

#ifdef Q_OS_WIN
    // OpenVPN selects its own management port; the helper reports the resolved port and the OpenVPN
    // PID so we can verify the management peer once connected.
    unsigned int port = 0;
    unsigned long pid = 0;
    const bool ok = helper_->executeOpenVPN(config_, httpProxy, httpPort, socksProxy, socksPort, port, pid, connectErrorDetail_);
    if (ok) {
        stateVariables_.openVpnPort = port;
        stateVariables_.openVpnPid = pid;
    }
    return ok;
#else
    // On POSIX the management interface is a root-owned unix domain socket (fixed path); no port.
    return helper_->executeOpenVPN(config_, httpProxy, httpPort, socksProxy, socksPort, connectErrorDetail_);
#endif
}

void OpenVPNConnection::run()
{
    BIND_CRASH_HANDLER_FOR_THREAD();
#ifdef Q_OS_WIN
    // NOTE: The emergency connect OpenVPN server is old-old and generates data packets not supported by the DCO driver.
    const bool useDCODriver = !isCustomConfig_ && !sessionParams_.isEmergencyConnect && ExtraConfig::instance().useOpenVpnDCO() && !(sessionParams_.proxySettings.isProxyEnabled() && protocol_ == types::Protocol::OPENVPN_TCP);
    const bool adapterCreated = helper_->createOpenVpnAdapter(useDCODriver);
    helper_->enableDnsLeaksProtection();
#elif defined (Q_OS_LINUX)
    // NOTE: The emergency connect OpenVPN server is old-old and generates data packets not supported by the DCO driver.
    // Custom configs never forward the proxy (see runOpenVPN), so they cannot hit the DCO/proxy conflict.
    const bool useDCODriver = !sessionParams_.isEmergencyConnect && ExtraConfig::instance().useOpenVpnDCO() &&
                              !(!isCustomConfig_ && sessionParams_.proxySettings.isProxyEnabled() && protocol_ == types::Protocol::OPENVPN_TCP);
    helper_->setOpenVpnDcoMode(useDCODriver);
#endif

    io_context_.restart();
#ifdef Q_OS_WIN
    if (!adapterCreated) {
        // Fail through the io_context instead of returning, so the teardown below still runs and
        // removes anything tapctl may have half-created.
        boost::asio::post(io_context_, boost::bind(&OpenVPNConnection::funcFailAdapterSetup, this));
    } else {
        boost::asio::post(io_context_, boost::bind(&OpenVPNConnection::funcRunOpenVPN, this));
    }
#else
    boost::asio::post(io_context_, boost::bind( &OpenVPNConnection::funcRunOpenVPN, this));
#endif
    io_context_.run();

#ifdef Q_OS_WIN
    helper_->disableDnsLeaksProtection();
    helper_->removeOpenVpnAdapter();
    // This prevents the adapter/network number from increasing on each connection.
    helper_->removeAppNetworkProfiles();
#endif
}

void OpenVPNConnection::onKillControllerTimer()
{
    qCInfo(LOG_CONNECTION) << "openvpn process not finished after " << KILL_TIMEOUT << "ms";
    qCInfo(LOG_CONNECTION) << "kill the openvpn process";
    killControllerTimer_.stop();
#ifdef Q_OS_WIN
    helper_->executeTaskKill(kTargetOpenVpn);
#else
    Helper_posix *helper_posix = dynamic_cast<Helper_posix *>(helper_);
    helper_posix->executeTaskKill(kTargetOpenVpn);
#endif

    setCurrentStateAndEmitDisconnected(STATUS_DISCONNECTED);
}

void OpenVPNConnection::funcRunOpenVPN()
{
    stateVariables_.elapsedTimer.start();

    int retries = 0;

    // run openvpn process. On Windows this also populates stateVariables_.openVpnPort/openVpnPid
    // (OpenVPN picks its own management port and the helper reports it back).
    while(!runOpenVPN()) {
        qCDebug(LOG_CONNECTION) << "Can't run OpenVPN";

        if (bStopThread_) {
            setCurrentStateAndEmitDisconnected(STATUS_DISCONNECTED);
            return;
        }

        // The helper sets the detail only when OpenVPN exited before binding its management
        // socket and the log has a fatal line (rejected directive, Options error). The same
        // config fails the same way, so skip the remaining attempts. An empty detail is a
        // launch failure that may be transient, and keeps the retries below.
        if (!connectErrorDetail_.isEmpty()) {
            qCCritical(LOG_CONNECTION) << "OpenVPN failed to start due to a rejected directive or options error";
            setCurrentStateAndEmitError(STATUS_DISCONNECTED, launchFailureError());
            return;
        }
        if (retries >= 2) {
            qCCritical(LOG_CONNECTION) << "Can't run openvpn process";
            setCurrentStateAndEmitError(STATUS_DISCONNECTED, launchFailureError());
            return;
        }
        retries++;

        msleep(1000);
    }

#ifdef Q_OS_WIN
    qCInfo(LOG_CONNECTION) << "ran openvpn process, management port:" << stateVariables_.openVpnPort;
#else
    // POSIX using domain sockets, so no port to report..
    qCInfo(LOG_CONNECTION) << "ran openvpn process";
#endif

    asyncConnectToManagementSocket();
}

#ifdef Q_OS_WIN
void OpenVPNConnection::funcFailAdapterSetup()
{
    if (bStopThread_) {
        setCurrentStateAndEmitDisconnected(STATUS_DISCONNECTED);
        return;
    }

    qCCritical(LOG_CONNECTION) << "Could not create the OpenVPN adapter";
    setCurrentStateAndEmitError(STATUS_DISCONNECTED, ConnectError::kAdapterNotInstalled);
}
#endif

#ifdef Q_OS_WIN
void OpenVPNConnection::waitForAdapterReady(const boost::system::error_code &err)
{
    // Every path that supersedes this wait (a newer CONNECTED, RECONNECTING, a disconnect) cancels the
    // timer on this io_context thread; the checks below cover a completion already queued at that point.
    if (err || bStopThread_ || getCurrentState() != STATUS_CONNECTED) {
        return;
    }

    const bool isPreferred = NetworkUtils_win::isIpv4AddressPreferred(connectionAdapterInfo_.ifIndex(),
                                                                      connectionAdapterInfo_.adapterIpV4());
    if (!isPreferred && adapterReadyElapsed_.elapsed() < NetworkUtils_win::kAddressPreferredMaxWaitMs) {
        adapterReadyTimer_.expires_after(std::chrono::milliseconds(NetworkUtils_win::kAddressPreferredPollMs));
        adapterReadyTimer_.async_wait(boost::bind(&OpenVPNConnection::waitForAdapterReady, this, boost::asio::placeholders::error));
        return;
    }

    qCInfo(LOG_CONNECTION) << "OpenVPN adapter" << (isPreferred ? "address preferred" : "wait timed out")
                           << "after" << adapterReadyElapsed_.elapsed() << "ms";
    emit connected(connectionAdapterInfo_);
}
#endif

void OpenVPNConnection::asyncConnectToManagementSocket()
{
#ifdef Q_OS_WIN
    boost::asio::ip::tcp::endpoint endpoint;
    endpoint.port(stateVariables_.openVpnPort);
    endpoint.address(boost::asio::ip::make_address("127.0.0.1"));
#else
    boost::asio::local::stream_protocol::endpoint endpoint(WS_OVPN_MGMT_SOCKET);
#endif
    stateVariables_.socket.reset(new ManagementSocket(io_context_));
    stateVariables_.socket->async_connect(endpoint, boost::bind(&OpenVPNConnection::funcConnectToOpenVPN, this,
                                                                boost::asio::placeholders::error));
}

#ifdef Q_OS_WIN
OpenVPNConnection::PeerCheck OpenVPNConnection::verifyOpenVpnPeer(unsigned long &outOtherState)
{
    outOtherState = 0;
    if (!stateVariables_.socket) {
        return PeerCheck::kRejected;
    }

    boost::system::error_code ec;
    const auto localEp = stateVariables_.socket->local_endpoint(ec);
    if (ec) {
        qCCritical(LOG_CONNECTION) << "verifyOpenVpnPeer: local_endpoint failed:" << QString::fromStdString(ec.message());
        return PeerCheck::kRejected;
    }

    const quint16 localPort = localEp.port();                                          // engine end (E)
    const quint16 managementPort = static_cast<quint16>(stateVariables_.openVpnPort);  // OpenVPN end (P)

    // The OpenVPN-side connection entry has local port == management port (P) and remote port == our
    // local port (E). Its owning PID must match the PID the helper reported for the process it
    // spawned (whose binary the helper signature-verified before launch, and whose handle the helper
    // keeps open so the PID cannot be reused while OpenVPN runs).
    DWORD ownerPid = 0;
    if (!WinUtils::getTcpConnectionOwnerPid(managementPort, localPort, ownerPid, &outOtherState)) {
        return outOtherState == WinUtils::kTcpTableReadFailed ? PeerCheck::kRejected : PeerCheck::kNotFound;
    }

    if (stateVariables_.openVpnPid == 0 || ownerPid != stateVariables_.openVpnPid) {
        qCCritical(LOG_CONNECTION) << "verifyOpenVpnPeer: management peer PID mismatch, expected"
                                   << stateVariables_.openVpnPid << "got" << ownerPid;
        return PeerCheck::kRejected;
    }

    qCInfo(LOG_CONNECTION) << "OpenVPN management peer verified (pid" << ownerPid << ", port" << managementPort
                           << ", after" << peerVerifyElapsed_.elapsed() << "ms)";
    return PeerCheck::kVerified;
}

void OpenVPNConnection::continueVerifyOpenVpnPeer(const boost::system::error_code &)
{
    unsigned long otherState = 0;
    const PeerCheck result = verifyOpenVpnPeer(otherState);
    if (result == PeerCheck::kVerified) {
        onManagementSocketReady();
        return;
    }

    // Only a missing entry is retried. A wrong owner is rejected at once.
    if (result == PeerCheck::kNotFound && peerVerifyElapsed_.elapsed() < PEER_VERIFY_MAX_WAIT_MS) {
        peerVerifyTimer_.expires_after(std::chrono::milliseconds(PEER_VERIFY_POLL_MS));
        peerVerifyTimer_.async_wait(boost::bind(&OpenVPNConnection::continueVerifyOpenVpnPeer, this,
                                                boost::asio::placeholders::error));
        return;
    }

    // Disconnect requested and the peer was never found: let the kill timer terminate OpenVPN.
    if (result == PeerCheck::kNotFound && bStopThread_) {
        return;
    }

    if (result == PeerCheck::kNotFound) {
        qCCritical(LOG_CONNECTION) << "verifyOpenVpnPeer: could not find owner PID for the management connection after"
                                   << peerVerifyElapsed_.elapsed() << "ms, matching entry state:" << otherState;
    }
    failOpenVpnPeerVerification();
}

void OpenVPNConnection::failOpenVpnPeerVerification()
{
    qCCritical(LOG_CONNECTION) << "OpenVPN management peer verification failed; aborting connection";
    QTimer::singleShot(0, &killControllerTimer_, SLOT(stop()));
    stateVariables_.socket.reset();
    helper_->executeTaskKill(kTargetOpenVpn);
    setCurrentStateAndEmitError(STATUS_DISCONNECTED, ConnectError::kLocalProcessNotResponding);
}
#endif

void OpenVPNConnection::onManagementSocketReady()
{
    qCInfo(LOG_CONNECTION) << "Program connected to openvpn socket";
    setCurrentState(STATUS_CONNECTED_TO_SOCKET);
    stateVariables_.buffer.reset(new boost::asio::streambuf());
    boost::asio::async_read_until(*stateVariables_.socket, *stateVariables_.buffer, "\n",
            boost::bind(&OpenVPNConnection::handleRead, this,
              boost::asio::placeholders::error, boost::asio::placeholders::bytes_transferred));

    if (bStopThread_)
    {
        funcDisconnect();
    }
}

void OpenVPNConnection::funcConnectToOpenVPN(const boost::system::error_code& err)
{
    if (err.value() == 0) {
        // Before exchanging anything (credentials, control commands) over the management interface,
        // verify the peer is the genuine, helper-spawned OpenVPN. This defeats a local attacker that
        // grabbed/co-bound the management socket to impersonate OpenVPN and harvest credentials or
        // spoof connection state.
#ifdef Q_OS_WIN
        peerVerifyElapsed_.start();
        continueVerifyOpenVpnPeer(boost::system::error_code());
#else
        onManagementSocketReady();
#endif
    }
    else
    {
        stateVariables_.socket.reset();

        // check timeout
        if (stateVariables_.elapsedTimer.elapsed() > MAX_WAIT_OPENVPN_ON_START)
        {
            qCCritical(LOG_CONNECTION) << "Can't connect to openvpn socket during"
                                    << (MAX_WAIT_OPENVPN_ON_START/1000) << "secs";
            setCurrentStateAndEmitError(STATUS_DISCONNECTED, ConnectError::kLocalProcessNotResponding);
            return;
        }

        // Back off before retrying. The connect can fail immediately (in particular a POSIX
        // unix-domain connect() while OpenVPN is still binding its socket), so re-arming with no
        // delay would busy-spin the io_context thread until the timeout above. Use an async timer
        // rather than a blocking sleep so the event loop stays responsive.
        connectRetryTimer_.expires_after(std::chrono::milliseconds(MANAGEMENT_SOCKET_RETRY_DELAY_MS));
        connectRetryTimer_.async_wait(boost::bind(&OpenVPNConnection::retryConnectToManagementSocket, this,
                                                  boost::asio::placeholders::error));
    }
}

void OpenVPNConnection::retryConnectToManagementSocket(const boost::system::error_code& err)
{
    // Timer cancelled (teardown) — do not re-arm the connect.
    if (err == boost::asio::error::operation_aborted) {
        return;
    }

    if (bStopThread_) {
        // Let the kill timer terminate the OpenVPN process we're unable to connect to.
        return;
    }

    asyncConnectToManagementSocket();
}

void OpenVPNConnection::handleRead(const boost::system::error_code &err, size_t bytes_transferred)
{
    Q_UNUSED(bytes_transferred);
    if (err.value() == 0)
    {
        std::istream is(stateVariables_.buffer.get());
        std::string resultLine;
        std::getline(is, resultLine);

        QString serverReply = QString::fromStdString(resultLine).trimmed();

        boost::system::error_code write_error;
        // skip log out BYTECOUNT
        if (!serverReply.contains(">BYTECOUNT:", Qt::CaseInsensitive))
        {
            qCInfo(LOG_OPENVPN) << redactManagementLine(serverReply);
        }
        if (serverReply.contains("HOLD:Waiting for hold release", Qt::CaseInsensitive))
        {
            boost::asio::write(*stateVariables_.socket, boost::asio::buffer("state on all\n"), boost::asio::transfer_all(), write_error);
        }
        else if (serverReply.startsWith("END") && stateVariables_.bWasStateNotification)
        {
            boost::asio::write(*stateVariables_.socket, boost::asio::buffer("log on\n"), boost::asio::transfer_all(), write_error);
        }
        else if (serverReply.contains("SUCCESS: real-time state notification set to ON", Qt::CaseInsensitive))
        {
            stateVariables_.bWasStateNotification = true;
            stateVariables_.isAcceptSigTermCommand_ = true;
        }
        else if (serverReply.contains("SUCCESS: real-time log notification set to ON", Qt::CaseInsensitive))
        {
            boost::asio::write(*stateVariables_.socket, boost::asio::buffer("bytecount 1\n"), boost::asio::transfer_all(), write_error);
        }
        else if (serverReply.contains("SUCCESS: bytecount interval changed", Qt::CaseInsensitive))
        {
            boost::asio::write(*stateVariables_.socket, boost::asio::buffer("hold release\n"), boost::asio::transfer_all(), write_error);
        }
        else if (serverReply.contains("PASSWORD:Need 'Auth' username/password", Qt::CaseInsensitive))
        {
            if (!username_.isEmpty())
            {
                char message[1024];
                snprintf(message, 1024, "username \"Auth\" \"%s\"\n", sanitizeString(username_).toUtf8().data());
                boost::asio::write(*stateVariables_.socket, boost::asio::buffer(message,strlen(message)), boost::asio::transfer_all(), write_error);
            }
            else if (isCustomConfig_)
            {
                emit userInputRequired(UserInputType::Username);
            }
            else
            {
                // Only custom configs prompt for credentials; for API/static IP locations a missing one is an auth failure.
                emitAuthErrorAndSigTerm(write_error);
            }
        }
        else if (serverReply.contains("PASSWORD:Need 'Private Key' password", Qt::CaseInsensitive))
        {
            if (!privKeyPassword_.isEmpty())
            {
                char message[1024];
                snprintf(message, 1024, "password \"Private Key\" \"%s\"\n", sanitizeString(privKeyPassword_).toUtf8().data());
                boost::asio::write(*stateVariables_.socket, boost::asio::buffer(message,strlen(message)), boost::asio::transfer_all(), write_error);
            }
            else
            {
                emit userInputRequired(UserInputType::PrivKeyPassword);
            }
        }
        else if (serverReply.contains("PASSWORD:Need 'HTTP Proxy' username/password", Qt::CaseInsensitive))
        {
            char message[1024];
            snprintf(message, 1024, "username \"HTTP Proxy\" \"%s\"\n", sanitizeString(sessionParams_.proxySettings.getUsername()).toUtf8().data());
            boost::asio::write(*stateVariables_.socket, boost::asio::buffer(message,strlen(message)), boost::asio::transfer_all(), write_error);
        }
        else if (serverReply.contains("'HTTP Proxy' username entered, but not yet verified", Qt::CaseInsensitive))
        {
            char message[1024];
            snprintf(message, 1024, "password \"HTTP Proxy\" \"%s\"\n", sanitizeString(sessionParams_.proxySettings.getPassword()).toUtf8().data());
            boost::asio::write(*stateVariables_.socket, boost::asio::buffer(message, strlen(message)), boost::asio::transfer_all(), write_error);
        }
        else if (serverReply.contains("'Auth' username entered, but not yet verified", Qt::CaseInsensitive))
        {
            if (!password_.isEmpty())
            {
                // See Command Parsing paragraph in management-notes.txt file of openvpn sources.
                // There are escaping rules for the openvpn password command.
                char message[1024];
                snprintf(message, 1024, "password \"Auth\" \"%s\"\n", sanitizeString(password_).toUtf8().data());
                boost::asio::write(*stateVariables_.socket, boost::asio::buffer(message, strlen(message)), boost::asio::transfer_all(), write_error);
            }
            else if (isCustomConfig_)
            {
                emit userInputRequired(UserInputType::Password);
            }
            else
            {
                // Only custom configs prompt for credentials; for API/static IP locations a missing one is an auth failure.
                emitAuthErrorAndSigTerm(write_error);
            }
        }
        else if (serverReply.contains("PASSWORD:Verification Failed: 'Auth'", Qt::CaseInsensitive))
        {
            emitAuthErrorAndSigTerm(write_error);
        }
        else if (serverReply.contains("FATAL:Error: private key password verification failed", Qt::CaseInsensitive))
        {
            emit error(ConnectError::kPrivKeyPasswordFailure);
            if (!stateVariables_.bSigTermSent)
            {
                boost::asio::write(*stateVariables_.socket, boost::asio::buffer("signal SIGTERM\n"), boost::asio::transfer_all(), write_error);
                stateVariables_.bSigTermSent = true;
            }
        }
        // OpenVPN 2.7 fails the dev-node lookup with "Adapter 'Windscribe' not found" (or
        // "TAP-Windows adapter '...' not found"); only the no-adapters-at-all fatal kept the 2.6 wording.
        else if ((serverReply.contains("There are no TAP-Windows", Qt::CaseInsensitive) &&
                  serverReply.contains("adapters on this system", Qt::CaseInsensitive)) ||
                 serverReply.contains(QRegularExpression("adapter '[^']*' not found", QRegularExpression::CaseInsensitiveOption)))
        {
            if (!stateVariables_.bTapErrorEmited)
            {
                emit error(ConnectError::kAdapterNotInstalled);
                stateVariables_.bTapErrorEmited = true;
                if (!stateVariables_.bSigTermSent)
                {
                    boost::asio::write(*stateVariables_.socket, boost::asio::buffer("signal SIGTERM\n"), boost::asio::transfer_all(), write_error);
                    stateVariables_.bSigTermSent = true;
                }
            }
        }
        else if (serverReply.startsWith(">BYTECOUNT:", Qt::CaseInsensitive))
        {
            QStringList pars = serverReply.split(":");
            if (pars.count() > 1)
            {
                QStringList pars2 = pars[1].split(",");
                if (pars2.count() == 2)
                {
                    quint64 l1 = pars2[0].toULongLong();
                    quint64 l2 = pars2[1].toULongLong();
                    if (stateVariables_.bFirstCalcStat)
                    {
                        stateVariables_.prevBytesRcved = l1;
                        stateVariables_.prevBytesXmited = l2;
                        emit statisticsUpdated(stateVariables_.prevBytesRcved, stateVariables_.prevBytesXmited, false);
                        stateVariables_.bFirstCalcStat = false;
                    }
                    else
                    {
                        emit statisticsUpdated(l1 - stateVariables_.prevBytesRcved, l2 - stateVariables_.prevBytesXmited, false);
                        stateVariables_.prevBytesRcved = l1;
                        stateVariables_.prevBytesXmited = l2;
                    }
                }
            }
        }
        else if (serverReply.startsWith(">STATE:", Qt::CaseInsensitive))
        {
            if (serverReply.contains("CONNECTED,SUCCESS", Qt::CaseInsensitive) && !stateVariables_.bRouteUpFailed)
            {
#ifdef Q_OS_WIN
                AdapterGatewayInfo vpnAdapter = AdapterUtils_win::getConnectedAdapterInfo(QString::fromWCharArray(kOpenVPNAdapterIdentifier));
                if (!vpnAdapter.isEmpty())
                {
                    if (connectionAdapterInfo_.adapterIpV4() != vpnAdapter.adapterIpV4())
                    {
                        qCCritical(LOG_CONNECTION) << "Error: Adapter IP detected from openvpn log not equal to the adapter IP from AdapterUtils_win::getConnectedAdapterInfo()";
                        WS_ASSERT(false);
                    }
                    connectionAdapterInfo_.setAdapterName(vpnAdapter.adapterName());
                    connectionAdapterInfo_.setDnsServers(vpnAdapter.dnsServers());
                    connectionAdapterInfo_.setIfIndex(vpnAdapter.ifIndex());
                }
                else
                {
                    qCCritical(LOG_CONNECTION) << "Can't detect connected VPN adapter";
                }
#endif

                QString remoteIp;
                if (parseConnectedSuccessReply(serverReply, remoteIp))
                {
                    connectionAdapterInfo_.setRemoteIp(types::IpAddress(remoteIp.toStdString()));
                }
                else
                {
                    qCCritical(LOG_CONNECTION) << "Can't parse CONNECTED,SUCCESS control message";
                }
                setCurrentState(STATUS_CONNECTED);
#ifdef Q_OS_WIN
                adapterReadyTimer_.cancel();
                adapterReadyElapsed_.start();
                waitForAdapterReady(boost::system::error_code());
#else
                emit connected(connectionAdapterInfo_);
#endif
            }
            else if (serverReply.contains("CONNECTED,ERROR", Qt::CaseInsensitive))
            {
                setCurrentState(STATUS_CONNECTED);
                emit error(ConnectError::kTransientTunnelFailure);
            }
            else if (serverReply.contains("RECONNECTING", Qt::CaseInsensitive))
            {
                stateVariables_.isAcceptSigTermCommand_ = false;
                stateVariables_.bWasStateNotification = false;
                setCurrentState(STATUS_CONNECTED_TO_SOCKET);
#ifdef Q_OS_WIN
                adapterReadyTimer_.cancel();
#endif
                emit reconnecting();
            }
        }
        else if (serverReply.startsWith(">LOG:", Qt::CaseInsensitive))
        {
            bool bContainsUDPWord = serverReply.contains("UDP", Qt::CaseInsensitive);
            if (serverReply.contains("Failed running command (--route-up)", Qt::CaseInsensitive))
            {
                // OpenVPN only warns when the DNS script fails, and would otherwise report the tunnel as connected.
                qCCritical(LOG_CONNECTION) << "Setting up DNS failed, stopping OpenVPN";
                stateVariables_.bRouteUpFailed = true;
                if (!stateVariables_.bSigTermSent)
                {
                    boost::asio::write(*stateVariables_.socket, boost::asio::buffer("signal SIGTERM\n"), boost::asio::transfer_all(),
                                       write_error);
                    stateVariables_.bSigTermSent = true;
                }
            }
            else if (bContainsUDPWord && serverReply.contains("No buffer space available (WSAENOBUFS) (code=10055)", Qt::CaseInsensitive))
            {
                emit error(ConnectError::kTransientTunnelFailure);
            }
            else if (bContainsUDPWord && serverReply.contains("No Route to Host (WSAEHOSTUNREACH) (code=10065)", Qt::CaseInsensitive))
            {
                emit error(ConnectError::kTransientTunnelFailure);
            }
            else if (bContainsUDPWord && serverReply.contains("Can't assign requested address (code=49)", Qt::CaseInsensitive))
            {
                emit error(ConnectError::kTransientTunnelFailure);
            }
            else if (bContainsUDPWord && serverReply.contains("No buffer space available (code=55)", Qt::CaseInsensitive))
            {
                emit error(ConnectError::kTransientTunnelFailure);
            }
            else if (bContainsUDPWord && serverReply.contains("Network is down (code=50)", Qt::CaseInsensitive))
            {
                emit error(ConnectError::kTransientTunnelFailure);
            }
            else if (serverReply.contains("TCP:", Qt::CaseInsensitive) && serverReply.contains("failed", Qt::CaseInsensitive))
            {
                emit error(ConnectError::kTransientTunnelFailure);
            }
            else if (serverReply.contains("connect to [AF_INET]127.0.0.1", Qt::CaseInsensitive) &&
                     serverReply.contains("Connection refused", Qt::CaseInsensitive))
            {
                qCInfo(LOG_CONNECTION) << "Localhost proxy (stunnel/wstunnel) connection refused, force-killing OpenVPN immediately";
                // We are on the io_context worker thread; marshal stop() to the timer's (engine) thread.
                QTimer::singleShot(0, &killControllerTimer_, SLOT(stop()));
                helper_->executeTaskKill(kTargetOpenVpn);
                setCurrentStateAndEmitDisconnected(STATUS_DISCONNECTED);
                return;
            }
            else if (serverReply.contains("Initialization Sequence Completed With Errors", Qt::CaseInsensitive))
            {
                emit error(ConnectError::kTransientTunnelFailure);
            }
#if defined (Q_OS_MACOS)
            else if (serverReply.contains("Opened") && serverReply.contains("device"))
#elif defined (Q_OS_LINUX)
            else if (serverReply.contains("TUN/TAP device") || serverReply.contains("DCO device"))
#endif
#if defined (Q_OS_MACOS) || defined (Q_OS_LINUX)
            {
                QString deviceName;
                if (parseDeviceOpenedReply(serverReply, deviceName))
                {
                    connectionAdapterInfo_.setAdapterName(deviceName);
                }
            }
#endif
            else if (serverReply.contains("PUSH: Received control message:", Qt::CaseInsensitive))
            {
                bool isRedirectDefaultGateway = true;
                if (!parsePushReply(serverReply, connectionAdapterInfo_, isRedirectDefaultGateway))
                {
                    qCCritical(LOG_CONNECTION) << "Can't parse PUSH Received control message";
                }

                if (isRedirectDefaultGateway)
                {
                    // We are going to set up the default gateway, so firewall is allowed after
                    // we have connected (the config-file directive is applied Engine-side).
                    isRedirectGatewayObserved_ = true;
                }
            } else if (serverReply.contains("write UDP: Unknown error (code=10065)") || serverReply.contains("write UDP: Unknown error (code=10054)")) {
                // These errors indicate socket was closed or otherwise unavailable for writing.
                setCurrentStateAndEmitDisconnected(STATUS_DISCONNECTED);
            }
        }
        checkErrorAndContinue(write_error, true);
    }
    else
    {
        qCInfo(LOG_CONNECTION) << "Read from openvpn socket connection failed, error:" << QString::fromStdString(err.message());
        setCurrentStateAndEmitDisconnected(STATUS_DISCONNECTED);
    }
}

void OpenVPNConnection::funcDisconnect()
{
#ifdef Q_OS_WIN
    adapterReadyTimer_.cancel();
#endif
    int curState = getCurrentState();
    if (!stateVariables_.bSigTermSent && (curState == STATUS_CONNECTED_TO_SOCKET || curState == STATUS_CONNECTED))
    {
        if (stateVariables_.isAcceptSigTermCommand_)
        {
            boost::system::error_code write_error;
            boost::asio::write(*stateVariables_.socket, boost::asio::buffer("signal SIGTERM\n"), boost::asio::transfer_all(), write_error);
            stateVariables_.bSigTermSent = true;
        }
        else
        {
            stateVariables_.bNeedSendSigTerm = true;
        }
    }
}

void OpenVPNConnection::checkErrorAndContinue(boost::system::error_code &write_error, bool bWithAsyncReadCall)
{
    if (write_error.value() != 0)
    {
        qCWarning(LOG_CONNECTION) << "Write to openvpn socket connection failed, error:" << QString::fromStdString(write_error.message());
        setCurrentStateAndEmitDisconnected(STATUS_DISCONNECTED);
    }
    else
    {
        if (bWithAsyncReadCall)
        {
            boost::asio::async_read_until(*stateVariables_.socket, *stateVariables_.buffer, "\n",
                boost::bind(&OpenVPNConnection::handleRead, this,
                  boost::asio::placeholders::error, boost::asio::placeholders::bytes_transferred));
        }
    }

    if (stateVariables_.bNeedSendSigTerm && stateVariables_.isAcceptSigTermCommand_ && !stateVariables_.bSigTermSent)
    {
        boost::system::error_code new_write_error;
        boost::asio::write(*stateVariables_.socket, boost::asio::buffer("signal SIGTERM\n"), boost::asio::transfer_all(), new_write_error);
        stateVariables_.bSigTermSent = true;
    }
}

void OpenVPNConnection::emitAuthErrorAndSigTerm(boost::system::error_code &write_error)
{
    emit error(ConnectError::kAuthFailure);
    if (!stateVariables_.bSigTermSent)
    {
        boost::asio::write(*stateVariables_.socket, boost::asio::buffer("signal SIGTERM\n"), boost::asio::transfer_all(), write_error);
        stateVariables_.bSigTermSent = true;
    }
}

void OpenVPNConnection::continueWithUsernameImpl()
{
    boost::system::error_code write_error;
    char message[1024];
    snprintf(message, 1024, "username \"Auth\" \"%s\"\n", sanitizeString(username_).toUtf8().data());
    boost::asio::write(*stateVariables_.socket, boost::asio::buffer(message,strlen(message)), boost::asio::transfer_all(), write_error);

    checkErrorAndContinue(write_error, false);
}

void OpenVPNConnection::continueWithPasswordImpl()
{
    boost::system::error_code write_error;
    char message[1024];
    snprintf(message, 1024, "password \"Auth\" \"%s\"\n", sanitizeString(password_).toUtf8().data());
    boost::asio::write(*stateVariables_.socket, boost::asio::buffer(message, strlen(message)), boost::asio::transfer_all(), write_error);

    checkErrorAndContinue(write_error, false);
}

void OpenVPNConnection::continueWithPrivKeyPasswordImpl()
{
    boost::system::error_code write_error;
    char message[1024];
    snprintf(message, 1024, "password \"Private Key\" \"%s\"\n", sanitizeString(privKeyPassword_).toUtf8().data());
    boost::asio::write(*stateVariables_.socket, boost::asio::buffer(message, strlen(message)), boost::asio::transfer_all(), write_error);

    checkErrorAndContinue(write_error, false);
}

// Sanitize a string for use in an OpenVPN management interface command.
// Newlines and carriage returns are stripped (they would break the line-oriented protocol),
// and backslashes, double-quotes, and tabs are escaped per the OpenVPN management-notes.txt
// "Command Parsing" rules.  The result is safe to embed inside a quoted argument.
QString OpenVPNConnection::sanitizeString(const QString &s)
{
    QString result = s;
    result.remove('\r');
    result.remove('\n');
    result.replace("\\", "\\\\");
    result.replace("\"", "\\\"");
    result.replace("\t", "\\t");
    return result;
}

QString OpenVPNConnection::redactManagementLine(const QString &line)
{
    // OpenVPN echoes management commands into its log: it masks the password itself, but not the username.
    static const QRegularExpression re(R"re(MANAGEMENT: CMD 'username "Auth" "((?:[^"\\]|\\.)*)")re");
    const QRegularExpressionMatch match = re.match(line);
    if (!match.hasMatch()) {
        return line;
    }
    QString result = line;
    return result.replace(match.capturedStart(1), match.capturedLength(1), Utils::redactCredential(match.captured(1)));
}

bool OpenVPNConnection::parsePushReply(const QString &reply, AdapterGatewayInfo &outConnectionAdapterInfo, bool &outRedirectDefaultGateway)
{
    int firstQuote = reply.indexOf('\'');
    int lastQuote = reply.lastIndexOf('\'');
    if (firstQuote == -1 || lastQuote == -1)
    {
        return false;
    }

    const QString str2 = reply.mid(firstQuote + 1, lastQuote - firstQuote - 1);
    const QStringList values = str2.split(',');

    outRedirectDefaultGateway = false;
    outConnectionAdapterInfo.clear();

    for (auto it : values)
    {
        // Match the option name exactly: a substring test makes "ifconfig-ipv6" hit the "ifconfig"
        // branch and fail IPv4 validation on its v6 argument, aborting the whole reply.
        const QStringList v = it.split(' ');
        const QString &option = v.first();

        if (it.contains("redirect-gateway def1", Qt::CaseInsensitive))
        {
            outRedirectDefaultGateway = true;
        }
        else if (option.compare("route-gateway", Qt::CaseInsensitive) == 0)
        {
            if (v.count() != 2)
            {
                qCCritical(LOG_CONNECTION) << "Can't parse route-gateway message";
                return false;
            }
            else
            {
                const QString ipStr = v[1];
                if (!NetworkingValidation::isIp(ipStr))
                {
                    qCCritical(LOG_CONNECTION) << "Can't parse route-gateway message (incorrect IPv4 address)";
                    return false;
                }
                else
                {
                    outConnectionAdapterInfo.addGatewayIp(types::IpAddress(ipStr.toStdString()));
                }
            }
        }
        else if (option.compare("ifconfig", Qt::CaseInsensitive) == 0)
        {
            if (v.count() != 3)
            {
                qCCritical(LOG_CONNECTION) << "Can't parse ifconfig message";
                return false;
            }
            else
            {
                const QString ipStr = v[1];
                if (!NetworkingValidation::isIp(ipStr))
                {
                    qCCritical(LOG_CONNECTION) << "Can't parse ifconfig message (incorrect IPv4 address)";
                    return false;
                }
                else
                {
                    outConnectionAdapterInfo.addAdapterIp(types::IpAddress(ipStr.toStdString()));
                }
            }
        }
        else if (option.compare("dhcp-option", Qt::CaseInsensitive) == 0)
        {
            if (v.count() != 3)
            {
                qCCritical(LOG_CONNECTION) << "Can't parse dhcp-option message";
                return false;
            }
            else
            {
                if (v[1] == QLatin1String("DNS"))
                {
                    const QString ipStr = v[2];
                    if (!NetworkingValidation::isIp(ipStr))
                    {
                        qCCritical(LOG_CONNECTION) << "Can't parse dhcp-option DNS message (incorrect IPv4 address)";
                        return false;
                    }
                    else
                    {
                        outConnectionAdapterInfo.addDnsServer(types::IpAddress(ipStr.toStdString()));
                    }
                }
            }
        }
    }
    return true;
}

bool OpenVPNConnection::parseDeviceOpenedReply(const QString &reply, QString &outDeviceName)
{
    const QStringList v = reply.split(',');
    if (v.count() < 3)
    {
        qCCritical(LOG_CONNECTION) << "Can't parse opened device message";
        return false;
    }
    const QStringList words = v.last().split(' ');
    int deviceIdx = words.indexOf("device");
    if (deviceIdx < 0) {
        deviceIdx = words.indexOf("Device");
    }
    if (deviceIdx < 0 || deviceIdx + 1 >= words.count())
    {
        qCCritical(LOG_CONNECTION) << "Can't find 'device' keyword in opened device message";
        return false;
    }
    outDeviceName = words[deviceIdx + 1];

    WS_ASSERT(outDeviceName.contains("tun"));
    return !outDeviceName.isEmpty();
}

bool OpenVPNConnection::parseConnectedSuccessReply(const QString &reply, QString &outRemoteIp)
{
    const QStringList v = reply.split(',');
    if (v.count() < 5)
    {
        qCCritical(LOG_CONNECTION) << "Can't parse CONNECT SUCCESS message (incorrect number of fields:" << v.count() << ")";
        return false;
    }
    else
    {
        outRemoteIp = v[4];
        if (outRemoteIp.isEmpty())
        {
            qCCritical(LOG_CONNECTION) << "Can't parse CONNECT SUCCESS message (remote ip is empty)";
            return false;
        }
    }
    return true;
}

