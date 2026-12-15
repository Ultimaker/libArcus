// Copyright (c) 2022 Ultimaker B.V.
// libArcus is released under the terms of the LGPLv3 or higher.

#ifndef ARCUS_PLATFORM_SOCKET_P_H
#define ARCUS_PLATFORM_SOCKET_P_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

namespace Arcus
{
namespace Private
{
typedef std::ptrdiff_t socket_size;

/**
 * Private class that wraps the TCP socket, in a platform-independent way thanks to Boost.Asio.
 *
 * All the methods must be called from the socket thread, except wake() and abort(), which can be called from any thread.
 * No method throws, the errors are reported through the return values.
 */
class PlatformSocket
{
public:
    /**
     * Which connection direction should be shutdown?
     */
    enum class ShutdownDirection
    {
        ShutdownRead, ///< Shutdown reads from the connection.
        ShutdownWrite, ///< Shutdown writes to the connection.
        ShutdownBoth, ///< Shutdown the connection both ways.
    };

    PlatformSocket();
    ~PlatformSocket();

    /**
     * Close the socket, and get it ready to be used again.
     */
    void reset();

    /**
     * Connect to an IP address and port.
     *
     * \param address The IP address to connect to.
     * \param port The port to bind to.
     *
     * \return true if the connection was successful, false if not.
     *
     * \note This call will block until the connection is established or fails, but it can be interrupted by abort().
     */
    bool connect(const std::string& address, uint16_t port);
    /**
     * Bind the socket to an address and port.
     *
     * \param address The IP address to bind to.
     * \param port The port to bind to.
     *
     * \return true if successful, false if not.
     */
    bool bind(const std::string& address, uint16_t port);
    /**
     * Mark the socket as listening for new connections.
     *
     * \param backlog The amount of queued connections to accept.
     *
     * \return true if successful, false if not.
     */
    bool listen(int backlog);
    /**
     * Accept the waiting incoming connection and use it as connected socket.
     *
     * \return true if successful, false if not.
     *
     * \note This call will block until there is a connection waiting to be accepted, but it can be interrupted by abort().
     */
    bool accept();
    /**
     * Close the socket.
     *
     * \return true if successful, false if not.
     */
    bool close();
    /**
     * Shutdown the socket.
     *
     * \param direction The direction to shutdown.
     *
     * \return true if successful, false if not.
     */
    bool shutdown(ShutdownDirection direction);

    /**
     * Flush all waiting data and discard it.
     *
     * This is mostly intended as an error recovery mechanism, if we detect a failure
     * in the messages sent over the wire, we can no longer be sure about the rest of
     * the data on the wire. So rather than trying to figure out if there is an actual
     * message hidden somewhere, just flush all data so we start with a clean slate.
     */
    void flush();

    /**
     * Write an unsigned 32-bit integer to the socket.
     *
     * \param data The integer to write. Will be converted from local endianness to network endianness.
     *
     * \return The amount of bytes written (4) or -1 if an error occurred.
     */
    socket_size writeUInt32(uint32_t data);
    /**
     * Write data to the the socket.
     *
     * \param size The amount of data to write.
     * \param data A pointer to the data to send.
     * \param on_readable Optional function to call when the data cannot be sent for now, because the other side is not
     * receiving it, and something has been received in the meantime. It must receive it, so that the two sides never
     * block each other while both of them are sending a lot of data.
     *
     * \return The amount of bytes written, or -1 if an error occurred.
     */
    socket_size writeBytes(std::size_t size, const char* data, const std::function<void()>& on_readable = nullptr);
    /**
     * Read an unsigned 32-bit integer from the socket.
     *
     * \param output A pointer to an integer that will be written to.
     *
     * \return The amount of bytes read (4), 0 if nothing was received before the receive timeout, or -1 if an error
     * occurred (including when the connection is closed).
     */
    socket_size readUInt32(uint32_t* output);
    /**
     * Read an amount of bytes from the socket.
     *
     * \param size The maximum amount of bytes to read.
     * \param output A pointer to a block of data that can be written to.
     *
     * \return The amount of bytes read (which may be lower than size), 0 if nothing was received before the receive
     * timeout, or -1 if an error occurred (including when the connection is closed).
     */
    socket_size readBytes(std::size_t size, char* output);

    /**
     * Set the timeout for the read-related methods.
     *
     * The readUInt32 and readBytes methods will wait for a certain amount of time when
     * there is not enough data available. This call will set the maximum amount of time these
     * calls will wait.
     *
     * \param timeout The amount of time in milliseconds to wait for data.
     */
    bool setReceiveTimeout(int timeout);

    /**
     * Wait until there is something to read on the socket, or until wake() is called.
     *
     * The thread sleeps during the wait, there is no polling.
     *
     * \param timeout The maximum amount of time in milliseconds to wait.
     *
     * \return true if there is data (or a connection event) waiting on the socket, false if the timeout
     * has elapsed or if the wait was interrupted by wake().
     *
     * \note Unlike the read-related methods, this one does not consume any data.
     */
    bool waitForReadable(int timeout);

    /**
     * Interrupt a thread that is waiting in waitForReadable(), e.g. because there is something new to send.
     *
     * This method can be called from any thread. If no thread is waiting, the next call to waitForReadable()
     * returns immediately.
     */
    void wake();

    /**
     * Interrupt a thread that is blocked in connect() or accept(), and close the socket.
     *
     * This method can be called from any thread.
     */
    void abort();

    /**
     * Return the last error code as reported by the underlying platform.
     */
    int getNativeErrorCode();

private:
    /**
     * Check without waiting if there is something to read on the socket (or if it is closed or in error), without consuming anything.
     *
     * The readiness events of the sockets are edge-triggered on some platforms, so something that is already waiting is not notified again.
     * This is why the events are always confirmed with this method, to behave as level-triggered.
     */
    bool isReadableNow();

    /**
     * Set the options of the socket that has just been connected.
     */
    void prepareConnectedSocket();

    /**
     * Wait until the socket is readable, or until the timeout has elapsed.
     *
     * \param timeout The maximum amount of time in milliseconds to wait.
     * \param interruptible If true, a call to wake() makes the method return false immediately.
     */
    bool waitReadable(int timeout, bool interruptible);

    /**
     * Wait until it is possible to send more data, which is only a hint: the caller has to try to send again. If on_readable
     * is set, it is called as soon as there is something to receive, as the other side may be waiting for it before it
     * can receive our data.
     *
     * \return false if the socket cannot be used anymore.
     */
    bool waitWritable(const std::function<void()>& on_readable);

    /**
     * Start the operations that notify when it is possible to send more data, and when there is something to receive if on_readable is set.
     */
    void startWaitsForWriting(const std::function<void()>& on_readable);

    /**
     * Run the I/O context until the given flag is set, which is done by the completion handler of the pending operation.
     */
    void runUntil(const bool& done);

    /**
     * Read exactly the given amount of bytes, waiting for the receive timeout at most.
     *
     * \return The amount of bytes read (size), 0 if no byte was received before the timeout, or -1 if an error occurred.
     */
    socket_size readExact(char* output, std::size_t size);

    boost::asio::io_context _io;
    boost::asio::ip::tcp::socket _socket;
    boost::asio::ip::tcp::acceptor _acceptor;

    int _receive_timeout; ///< Maximum waiting time for the read-related methods, in milliseconds.
    bool _wait_pending; ///< Is there an operation waiting for the socket to be readable?
    bool _readable; ///< Set by the operation waiting for the socket to be readable.
    bool _write_wait_pending; ///< Is there an operation waiting for the socket to be writable?
    bool _writable; ///< Set by the operation waiting for the socket to be writable.
    std::atomic<bool> _aborted; ///< Has abort() been called? In that case no connection can be made.
    std::atomic<bool> _wake_pending; ///< Is there a wake-up request that has not been handled yet?
    std::atomic<int> _last_error; ///< Last error code reported by the system.
};
} // namespace Private
} // namespace Arcus

#endif // ARCUS_PLATFORM_SOCKET_P_H
