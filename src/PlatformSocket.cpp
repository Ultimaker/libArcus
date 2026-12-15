// Copyright (c) 2022 Ultimaker B.V.
// libArcus is released under the terms of the LGPLv3 or higher.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/post.hpp>

#include "PlatformSocket_p.h"

using namespace Arcus::Private;
namespace asio = boost::asio;
using asio::ip::tcp;
using boost::system::error_code;

namespace
{
// Messages use the network byte order (big endian)
std::array<char, 4> encodeUInt32(uint32_t value)
{
    return { static_cast<char>((value >> 24) & 0xff), static_cast<char>((value >> 16) & 0xff), static_cast<char>((value >> 8) & 0xff), static_cast<char>(value & 0xff) };
}

uint32_t decodeUInt32(const std::array<char, 4>& bytes)
{
    return (static_cast<uint32_t>(static_cast<unsigned char>(bytes[0])) << 24) | (static_cast<uint32_t>(static_cast<unsigned char>(bytes[1])) << 16)
         | (static_cast<uint32_t>(static_cast<unsigned char>(bytes[2])) << 8) | static_cast<uint32_t>(static_cast<unsigned char>(bytes[3]));
}
} // namespace

PlatformSocket::PlatformSocket()
    : _socket(_io)
    , _acceptor(_io)
    , _receive_timeout(250)
    , _wait_pending(false)
    , _readable(false)
    , _write_wait_pending(false)
    , _writable(false)
    , _socket_thread(std::thread::id())
    , _wake_requested(false)
    , _wake_pending(false)
    , _last_error(0)
{
}

PlatformSocket::~PlatformSocket()
{
    closeNow();
}

bool PlatformSocket::create()
{
    // The actual socket is opened when connecting or binding, and from now on only this thread uses it
    _socket_thread = std::this_thread::get_id();

    // Forget anything that was asked for a previous use of the socket
    _wake_requested = false;
    _io.restart();
    _io.poll();
    return true;
}

bool PlatformSocket::isSocketThread() const
{
    const std::thread::id socket_thread = _socket_thread;
    return socket_thread == std::thread::id() || socket_thread == std::this_thread::get_id();
}

bool PlatformSocket::connect(const std::string& address, uint16_t port)
{
    error_code ec;
    const asio::ip::address_v4 ip = asio::ip::make_address_v4(address, ec);
    if (ec)
    {
        _last_error = ec.value();
        return false;
    }

    bool done = false;
    _socket.async_connect(tcp::endpoint(ip, port),
                          [&](const error_code& result)
                          {
                              ec = result;
                              done = true;
                          });
    runUntil(done);

    if (ec)
    {
        _last_error = ec.value();
        error_code ignored;
        _socket.close(ignored);
        return false;
    }

    prepareConnectedSocket();
    return true;
}

bool PlatformSocket::bind(const std::string& address, uint16_t port)
{
    error_code ec;
    const asio::ip::address_v4 ip = asio::ip::make_address_v4(address, ec);
    if (! ec)
    {
        const tcp::endpoint endpoint(ip, port);
        _acceptor.open(endpoint.protocol(), ec);
        if (! ec)
        {
            // The reuse of the address is deliberately not enabled, so that binding fails if the port is already used
            _acceptor.bind(endpoint, ec);
        }
    }

    if (ec)
    {
        _last_error = ec.value();
        return false;
    }

    return true;
}

bool PlatformSocket::listen(int backlog)
{
    error_code ec;
    _acceptor.listen(backlog, ec);
    if (ec)
    {
        _last_error = ec.value();
        return false;
    }

    return true;
}

bool PlatformSocket::accept()
{
    error_code ec;
    bool done = false;
    _acceptor.async_accept(_socket,
                           [&](const error_code& result)
                           {
                               ec = result;
                               done = true;
                           });
    runUntil(done);

    // We don't want any other connection
    error_code ignored;
    _acceptor.close(ignored);

    if (ec)
    {
        _last_error = ec.value();
        return false;
    }

    prepareConnectedSocket();
    return true;
}

bool PlatformSocket::close()
{
    if (! isSocketThread())
    {
        // The socket thread may be blocked, e.g. in accept(), and it is the only one that can safely use the socket. It will
        // complete the pending operation with an error as soon as it handles this request.
        asio::post(_io, [this]() { closeNow(); });
        return true;
    }

    return closeNow();
}

bool PlatformSocket::closeNow()
{
    error_code ec;
    error_code ignored;
    _socket.close(ec);
    _acceptor.close(ignored);

    // Let the handlers of the operations that have just been cancelled complete
    _io.restart();
    _io.poll();
    _wait_pending = false;
    _readable = false;
    _write_wait_pending = false;
    _writable = false;

    if (ec)
    {
        _last_error = ec.value();
        return false;
    }

    return true;
}

bool PlatformSocket::shutdown(PlatformSocket::ShutdownDirection direction)
{
    if (! isSocketThread())
    {
        asio::post(_io, [this, direction]() { shutdown(direction); });
        return true;
    }

    tcp::socket::shutdown_type type = tcp::socket::shutdown_both;
    switch (direction)
    {
    case ShutdownDirection::ShutdownRead:
        type = tcp::socket::shutdown_receive;
        break;
    case ShutdownDirection::ShutdownWrite:
        type = tcp::socket::shutdown_send;
        break;
    case ShutdownDirection::ShutdownBoth:
        type = tcp::socket::shutdown_both;
        break;
    }

    error_code ec;
    _socket.shutdown(type, ec);
    if (ec)
    {
        _last_error = ec.value();
        return false;
    }

    return true;
}

void PlatformSocket::flush()
{
    std::vector<char> buffer(4096);
    error_code ec;

    std::size_t available = _socket.available(ec);
    while (! ec && available > 0)
    {
        const std::size_t read = _socket.read_some(asio::buffer(buffer.data(), std::min(available, buffer.size())), ec);
        if (ec)
        {
            break;
        }
        available -= std::min(available, read);
        if (available == 0)
        {
            available = _socket.available(ec);
        }
    }
}

socket_size PlatformSocket::writeUInt32(uint32_t data)
{
    const std::array<char, 4> bytes = encodeUInt32(data);
    return writeBytes(bytes.size(), bytes.data());
}

socket_size PlatformSocket::writeBytes(std::size_t size, const char* data)
{
    std::size_t written = 0;
    bool retry_after_wait_started = false;
    while (written < size)
    {
        error_code ec;
        const std::size_t sent = _socket.write_some(asio::buffer(data + written, size - written), ec);
        written += sent;
        if (sent > 0)
        {
            retry_after_wait_started = false;
        }

        if (ec == asio::error::would_block || ec == asio::error::try_again)
        {
            // The system buffer is full, we have to wait for the other side to receive the data
            startWaitsForWriting();
            if (! retry_after_wait_started)
            {
                // The buffer may have been emptied between the failure and the start of the waits, which does not trigger the events. So try again before waiting.
                retry_after_wait_started = true;
                continue;
            }

            if (! waitWritable())
            {
                return -1;
            }
        }
        else if (ec)
        {
            _last_error = ec.value();
            return -1;
        }
    }

    return static_cast<socket_size>(written);
}

void PlatformSocket::startWaitsForWriting()
{
    if (! _write_wait_pending)
    {
        _write_wait_pending = true;
        _writable = false;
        _socket.async_wait(tcp::socket::wait_write,
                           [this](const error_code& ec)
                           {
                               _write_wait_pending = false;
                               _writable = ec != asio::error::operation_aborted;
                           });
    }
    if (_receive_handler && ! _wait_pending)
    {
        _wait_pending = true;
        _readable = false;
        _socket.async_wait(tcp::socket::wait_read,
                           [this](const error_code& ec)
                           {
                               _wait_pending = false;
                               _readable = ec != asio::error::operation_aborted;
                           });
    }
}

bool PlatformSocket::waitWritable()
{
    if (! _socket.is_open())
    {
        return false;
    }

    if (_receive_handler && isReadableNow())
    {
        _readable = false;
        _receive_handler();
        return true; // Try to send again
    }

    // The wait is limited, as a safety net in case an event would be missed
    _io.restart();
    _io.run_one_for(std::chrono::milliseconds(100));

    _writable = false;
    if (_receive_handler && _readable)
    {
        _readable = false;
        if (isReadableNow())
        {
            _receive_handler();
        }
    }

    return _socket.is_open();
}

void PlatformSocket::prepareConnectedSocket()
{
    error_code ignored;
    // The messages are sent as a whole, we don't want them to wait for anything
    _socket.set_option(tcp::no_delay(true), ignored);
    // All the waits are done by us, so that the thread never blocks on something that may take a long time
    _socket.non_blocking(true, ignored);
}

socket_size PlatformSocket::readExact(char* output, std::size_t size)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(_receive_timeout);
    std::size_t received = 0;

    while (received < size)
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (! waitReadable(static_cast<int>(std::max<std::chrono::milliseconds::rep>(remaining, 0)), false))
        {
            // Nothing at all is not an error, but a partial value is
            return received == 0 ? 0 : -1;
        }

        error_code ec;
        received += _socket.read_some(asio::buffer(output + received, size - received), ec);
        if (ec && ec != asio::error::would_block && ec != asio::error::try_again)
        {
            _last_error = ec.value();
            return -1;
        }
    }

    return static_cast<socket_size>(size);
}

socket_size PlatformSocket::readUInt32(uint32_t* output)
{
    std::array<char, 4> bytes;
    const socket_size result = readExact(bytes.data(), bytes.size());
    if (result == static_cast<socket_size>(bytes.size()))
    {
        *output = decodeUInt32(bytes);
    }

    return result;
}

socket_size PlatformSocket::readBytes(std::size_t size, char* output)
{
    if (size == 0)
    {
        return 0;
    }

    if (! waitReadable(_receive_timeout, false))
    {
        return 0;
    }

    error_code ec;
    const std::size_t received = _socket.read_some(asio::buffer(output, size), ec);
    if (ec == asio::error::would_block || ec == asio::error::try_again)
    {
        return 0;
    }
    if (ec)
    {
        _last_error = ec.value();
        return -1;
    }

    return static_cast<socket_size>(received);
}

bool PlatformSocket::setReceiveTimeout(int timeout)
{
    _receive_timeout = timeout;
    return true;
}

void PlatformSocket::setReceiveHandler(const std::function<void()>& handler)
{
    _receive_handler = handler;
}

bool PlatformSocket::waitForReadable(int timeout)
{
    return waitReadable(timeout, true);
}

bool PlatformSocket::isReadableNow()
{
    char byte;
    error_code ec;
    _socket.receive(asio::buffer(&byte, 1), tcp::socket::message_peek, ec);
    return ec != asio::error::would_block && ec != asio::error::try_again;
}

bool PlatformSocket::waitReadable(int timeout, bool interruptible)
{
    if (! _socket.is_open())
    {
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);

    while (true)
    {
        if (isReadableNow())
        {
            _readable = false;
            return true;
        }

        // A wake-up request received while we were busy (e.g. sending) is not lost
        if (interruptible && _wake_requested.exchange(false))
        {
            return false;
        }

        if (! _wait_pending)
        {
            _wait_pending = true;
            _readable = false;
            _socket.async_wait(tcp::socket::wait_read,
                               [this](const error_code& ec)
                               {
                                   _wait_pending = false;
                                   // On errors we also report that the socket is readable, so that the error is handled by the reading method
                                   _readable = ec != asio::error::operation_aborted;
                               });
        }

        // What may have arrived since the first check is not notified if it was before the operation above was started
        if (isReadableNow())
        {
            _readable = false;
            return true;
        }

        const auto remaining = std::max(deadline - std::chrono::steady_clock::now(), std::chrono::steady_clock::duration::zero());
        _io.restart();
        const std::size_t handled = _io.run_one_for(remaining);

        if (_readable)
        {
            _readable = false;
            if (isReadableNow())
            {
                return true;
            }
            // Spurious event, e.g. for something that has been read in the meantime
        }

        if (handled == 0 || ! _socket.is_open())
        {
            // Timeout
            return false;
        }

        if (interruptible)
        {
            // Woken up, or spurious event
            _wake_requested.exchange(false);
            return false;
        }
    }
}

void PlatformSocket::wake()
{
    _wake_requested = true;

    // A single pending operation is enough, however many messages are sent in the meantime
    if (! _wake_pending.exchange(true))
    {
        asio::post(_io, [this]() { _wake_pending = false; });
    }
}

void PlatformSocket::runUntil(const bool& done)
{
    while (! done)
    {
        _io.restart();
        if (_io.run_one() == 0)
        {
            break;
        }
    }
}

int PlatformSocket::getNativeErrorCode()
{
    return _last_error;
}
