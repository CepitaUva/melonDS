/*
    Copyright 2016-2026 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

#include "StreamServer.h"

#include <algorithm>
#include <utility>

#include <QTcpSocket>
#include <QHostAddress>
#include <QAbstractSocket>
#include <QNetworkInterface>
#include <QBuffer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QDebug>

// ---------------------------------------------------------------------
// StreamHttpServer - serves the single static client page over plain HTTP
// ---------------------------------------------------------------------

// TODO(skeleton): move this into a .qrc resource (stream_client.html) once
// the page is fleshed out; embedding it as a string is fine to get the
// skeleton compiling and testable first.
static const char* kClientPageHtml = R"HTML(<!DOCTYPE html>
<html>
<head>
    <meta charset="utf-8">
    <meta name="viewport" content="width=device-width, initial-scale=1, user-scalable=no">
    <title>melonDS - touch screen</title>
    <style>
        html, body { margin:0; padding:0; background:#000; height:100%; overflow:hidden; }
        #screen { width:100vw; height:100vh; object-fit:contain; touch-action:none; image-rendering:pixelated; }
        #status { position:fixed; top:4px; left:8px; color:#0f0; font:12px monospace; opacity:0.6; }
    </style>
</head>
<body>
    <canvas id="screen" width="256" height="192"></canvas>
    <div id="status">connecting...</div>
    <script>
        // NOTE: this is placeholder client JS for the skeleton. See
        // StreamServer.cpp for the corresponding server-side protocol:
        //   - binary WS messages = JPEG frame of the bottom screen
        //   - client sends {"t":"touch","x":0..1,"y":0..1} / {"t":"up"}
        const canvas = document.getElementById('screen');
        const ctx = canvas.getContext('2d');
        const status = document.getElementById('status');

        const wsPort = location.port ? (parseInt(location.port) + 1) : 8081;
        const ws = new WebSocket(`ws://${location.hostname}:${wsPort}`);
        ws.binaryType = 'blob';

        ws.onopen = () => status.textContent = 'connected';
        ws.onclose = () => status.textContent = 'disconnected';

        ws.onmessage = async (ev) => {
            const bitmap = await createImageBitmap(ev.data);
            ctx.drawImage(bitmap, 0, 0, canvas.width, canvas.height);
        };

        function sendTouch(type, clientX, clientY) {
            if (ws.readyState !== WebSocket.OPEN) return;
            const rect = canvas.getBoundingClientRect();
            const x = Math.min(1, Math.max(0, (clientX - rect.left) / rect.width));
            const y = Math.min(1, Math.max(0, (clientY - rect.top) / rect.height));
            ws.send(JSON.stringify({ t: type, x, y }));
        }

        canvas.addEventListener('pointerdown', e => { canvas.setPointerCapture(e.pointerId); sendTouch('touch', e.clientX, e.clientY); });
        canvas.addEventListener('pointermove', e => { if (e.buttons & 1) sendTouch('touch', e.clientX, e.clientY); });
        canvas.addEventListener('pointerup',   e => { ws.send(JSON.stringify({ t: 'up' })); });
        canvas.addEventListener('pointercancel', e => { ws.send(JSON.stringify({ t: 'up' })); });
    </script>
</body>
</html>
)HTML";

StreamHttpServer::StreamHttpServer(QObject* parent) : QTcpServer(parent) {}

void StreamHttpServer::incomingConnection(qintptr socketDescriptor)
{
    QTcpSocket* socket = new QTcpSocket(this);
    socket->setSocketDescriptor(socketDescriptor);
    connect(socket, &QTcpSocket::readyRead, this, &StreamHttpServer::onReadyRead);
    connect(socket, &QTcpSocket::disconnected, socket, &QTcpSocket::deleteLater);
}

void StreamHttpServer::onReadyRead()
{
    QTcpSocket* socket = qobject_cast<QTcpSocket*>(sender());
    if (!socket) return;

    // we don't care about the actual request (method/path/headers) -
    // there's only one page to serve. just drain the request and reply.
    socket->readAll();
    serveClientPage(socket);
}

void StreamHttpServer::serveClientPage(QTcpSocket* socket)
{
    QByteArray body(kClientPageHtml);
    QByteArray response;
    response += "HTTP/1.1 200 OK\r\n";
    response += "Content-Type: text/html; charset=utf-8\r\n";
    response += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    response += "Connection: close\r\n";
    response += "\r\n";
    response += body;

    socket->write(response);
    socket->flush();
    socket->disconnectFromHost();
}


// ---------------------------------------------------------------------
// StreamServer
// ---------------------------------------------------------------------

StreamServer::StreamServer(QObject* parent) : QObject(parent)
{
}

StreamServer::~StreamServer()
{
    stop();
}

bool StreamServer::start(quint16 httpPort)
{
    if (running)
        return true;

    httpServer = new StreamHttpServer(this);
    if (!httpServer->listen(QHostAddress::AnyIPv4, httpPort))
    {
        qWarning() << "StreamServer: failed to bind HTTP port" << httpPort
                   << httpServer->errorString();
        delete httpServer;
        httpServer = nullptr;
        return false;
    }

    wsServer = new QWebSocketServer(QStringLiteral("melonDS bottom screen"),
                                     QWebSocketServer::NonSecureMode, this);
    if (!wsServer->listen(QHostAddress::AnyIPv4, httpPort + 1))
    {
        qWarning() << "StreamServer: failed to bind WS port" << (httpPort + 1)
                   << wsServer->errorString();
        httpServer->close();
        delete httpServer;
        httpServer = nullptr;
        delete wsServer;
        wsServer = nullptr;
        return false;
    }

    connect(wsServer, &QWebSocketServer::newConnection, this, &StreamServer::onNewWsConnection);

    port = httpPort;
    running = true;

    // Frames pushed from the emu thread just get copied into a buffer;
    // this timer drains that buffer and does the actual (comparatively
    // expensive) JPEG encode + broadcast on the Qt/network thread, at a
    // capped rate, so a fast emu thread can never pile up encode work.
    auto* encodeTimer = new QTimer(this);
    encodeTimer->setInterval(1000 / 30); // cap streaming at 30fps
    connect(encodeTimer, &QTimer::timeout, this, &StreamServer::encodeAndBroadcastPending);
    encodeTimer->start();

    return true;
}

void StreamServer::stop()
{
    if (!running)
        return;

    for (QWebSocket* client : std::as_const(clients))
        client->close();
    clients.clear();

    if (wsServer) { wsServer->close(); delete wsServer; wsServer = nullptr; }
    if (httpServer) { httpServer->close(); delete httpServer; httpServer = nullptr; }

    running = false;
}

QString StreamServer::clientUrl() const
{
    if (!running)
        return QString();

    // pick the first non-loopback IPv4 address we can find; good enough
    // for the common "one wifi router" case this feature targets.
    // TODO(skeleton): if there are multiple candidates (ethernet + wifi,
    // VPN adapters, etc) this should let the user pick, or at least list
    // all of them instead of silently taking the first one.
    for (const QHostAddress& addr : QNetworkInterface::allAddresses())
    {
        if (addr.protocol() != QAbstractSocket::IPv4Protocol) continue;
        if (addr.isLoopback()) continue;

        return QStringLiteral("http://%1:%2").arg(addr.toString()).arg(port);
    }

    return QString();
}

void StreamServer::pushBottomFrame(const void* bgraBuffer)
{
    if (!running)
        return;

    QMutexLocker lock(&frameMutex);
    pendingFrameBGRA = QByteArray(reinterpret_cast<const char*>(bgraBuffer), 256 * 192 * 4);
    frameDirty = true;
}

void StreamServer::encodeAndBroadcastPending()
{
    if (clients.isEmpty())
        return;

    QByteArray raw;
    {
        QMutexLocker lock(&frameMutex);
        if (!frameDirty)
            return;
        raw = pendingFrameBGRA;
        frameDirty = false;
    }

    if (raw.size() != 256 * 192 * 4)
        return;

    // GPU::GetFramebuffers() hands back BGRA8888; QImage's Format_ARGB32
    // matches that byte order on little-endian (which is all we support
    // anyway), so this is a zero-conversion wrap, not a copy+swizzle.
    QImage frame(reinterpret_cast<const uchar*>(raw.constData()), 256, 192, QImage::Format_ARGB32);

    QByteArray jpeg;
    QBuffer buf(&jpeg);
    buf.open(QIODevice::WriteOnly);
    frame.save(&buf, "JPG", 80);

    for (QWebSocket* client : std::as_const(clients))
        client->sendBinaryMessage(jpeg);
}

void StreamServer::onNewWsConnection()
{
    QWebSocket* client = wsServer->nextPendingConnection();
    if (!client) return;

    connect(client, &QWebSocket::disconnected, this, &StreamServer::onWsDisconnected);
    connect(client, &QWebSocket::textMessageReceived, this, &StreamServer::onWsTextMessage);

    clients.append(client);
}

void StreamServer::onWsDisconnected()
{
    QWebSocket* client = qobject_cast<QWebSocket*>(sender());
    if (!client) return;

    clients.removeAll(client);
    client->deleteLater();
}

void StreamServer::onWsTextMessage(const QString& message)
{
    QJsonDocument doc = QJsonDocument::fromJson(message.toUtf8());
    if (!doc.isObject())
        return;

    QJsonObject obj = doc.object();
    QString type = obj.value(QStringLiteral("t")).toString();

    if (type == QStringLiteral("touch"))
    {
        double nx = obj.value(QStringLiteral("x")).toDouble();
        double ny = obj.value(QStringLiteral("y")).toDouble();

        int x = std::clamp((int)(nx * 256), 0, 255);
        int y = std::clamp((int)(ny * 192), 0, 191);

        emit touchEvent(x, y);
    }
    else if (type == QStringLiteral("up"))
    {
        emit releaseEvent();
    }
}
