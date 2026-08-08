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

#ifndef STREAMSERVER_H
#define STREAMSERVER_H

// StreamServer
// ------------
// Streams the DS bottom (touch) screen to any device on the local network
// via a small embedded HTTP + WebSocket server, and injects touch input
// received from the client straight into the emulation core.
//
// Usage (see EmuInstance for the actual wiring):
//   - call start(port) once, from the Qt/main thread
//   - call pushBottomFrame(bgraBuffer) every emulated frame, from the emu
//     thread; frames are queued and the actual JPEG encode + WS broadcast
//     happens on the server's own thread so the emu thread never blocks
//     waiting on network I/O
//   - connect to touchEvent(x, y) / releaseEvent() to forward input to
//     EmuInstance::touchScreen() / EmuInstance::releaseScreen()
//
// Video is sent as JPEG-encoded binary WebSocket frames (256x192 native,
// cheap to encode, plenty small for LAN wifi at 30-60fps). Input arrives
// as small JSON text frames: {"t":"touch","x":0.42,"y":0.77} or {"t":"up"}
// with x/y normalized to the 0..1 range of the canvas the client draws to.

#include <QObject>
#include <QWebSocketServer>
#include <QWebSocket>
#include <QTcpServer>
#include <QList>
#include <QMutex>
#include <QImage>
#include <QByteArray>
#include <QThread>

class QTcpSocket;

// Minimal HTTP server that only ever serves one thing: the static
// HTML/JS client page (index.html-equivalent). Kept separate from the
// WebSocket server because Qt doesn't let a single QTcpServer speak both
// plain HTTP and the WS upgrade handshake cleanly on the same class.
class StreamHttpServer : public QTcpServer
{
    Q_OBJECT

public:
    explicit StreamHttpServer(QObject* parent = nullptr);

protected:
    void incomingConnection(qintptr socketDescriptor) override;

private slots:
    void onReadyRead();

private:
    void serveClientPage(QTcpSocket* socket);
};


class StreamServer : public QObject
{
    Q_OBJECT

public:
    explicit StreamServer(QObject* parent = nullptr);
    ~StreamServer() override;

    // Starts the HTTP server on httpPort and the WebSocket server on
    // httpPort+1. Returns false if either socket failed to bind (port
    // already in use, etc).
    bool start(quint16 httpPort = 8080);
    void stop();
    bool isRunning() const { return running; }

    // URL to type into the phone's browser, e.g. "http://192.168.1.23:8080".
    // Empty if not running or no suitable local network address was found.
    QString clientUrl() const;

    // Called from the emu thread once per frame. buffer must point to
    // 256*192 BGRA8888 pixels (same layout GPU::GetFramebuffers() hands
    // back for the software renderer). This copies the buffer and returns
    // immediately - the actual JPEG encode happens asynchronously so we
    // never stall emulation waiting on network/image code.
    void pushBottomFrame(const void* bgraBuffer);

signals:
    // Emitted on receipt of input from any connected client.
    // x, y are already scaled to DS touchscreen space: 0..255, 0..191.
    void touchEvent(int x, int y);
    void releaseEvent();

private slots:
    void onNewWsConnection();
    void onWsDisconnected();
    void onWsTextMessage(const QString& message);
    void encodeAndBroadcastPending();

private:
    QWebSocketServer* wsServer = nullptr;
    StreamHttpServer* httpServer = nullptr;
    QList<QWebSocket*> clients;

    bool running = false;
    quint16 port = 0;

    // latest raw frame handed off from the emu thread, plus a flag so the
    // encode step (below) only does work when a new frame actually arrived
    QMutex frameMutex;
    QByteArray pendingFrameBGRA; // 256*192*4 bytes
    bool frameDirty = false;
};

#endif // STREAMSERVER_H
