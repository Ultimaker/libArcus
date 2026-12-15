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
    : socket_(io_)
    , acceptor_(io_)
    , receive_timeout_(250)
    , wait_pending_(false)
    , readable_(false)
    , write_wait_pending_(false)
    , writable_(false)
    , socket_thread_(std::thread::id())
    , wake_requested_(false)
    , wake_pending_(false)
    , last_error_(0)
{
}

PlatformSocket::~PlatformSocket()
{
    closeNow();
}

bool PlatformSocket::create()
{
    // The actual socket is opened when connecting or binding, and from now on only this thread uses it
    socket_thread_ = std::this_thread::get_id();

    // Forget anything that was asked for a previous use of the socket
    wake_requested_ = false;
    io_.restart();
    io_.poll();
    return true;
}

bool PlatformSocket::isSocketThread() const
{
    const std::thread::id socket_thread = socket_thread_;
    return socket_thread == std::thread::id() || socket_thread == std::this_thread::get_id();
}

bool PlatformSocket::connect(const std::string& address, uint16_t port)
{
    error_code ec;
    const asio::ip::address_v4 ip = asio::ip::make_address_v4(address, ec);
    if (ec)
    {
        last_error_ = ec.value();
        return false;
    }

    bool done = false;
    socket_.async_connect(tcp::endpoint(ip, port),
                          [&](const error_code& result)
                          {
                              ec = result;
                              done = true;
                          });
    runUntil(done);

    if (ec)
    {
        last_error_ = ec.value();
        error_code ignored;
        socket_.close(ignored);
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
        acceptor_.open(endpoint.protocol(), ec);
        if (! ec)
        {
            // The reuse of the address is deliberately not enabled, so that binding fails if the port is already used
            acceptor_.bind(endpoint, ec);
        }
    }

    if (ec)
    {
        last_error_ = ec.value();
        return false;
    }

    return true;
}

bool PlatformSocket::listen(int backlog)
{
    error_code ec;
    acceptor_.listen(backlog, ec);
    if (ec)
    {
        last_error_ = ec.value();
        return false;
    }

    return true;
}

bool PlatformSocket::accept()
{
    error_code ec;
    bool done = false;
    acceptor_.async_accept(socket_,
                           [&](const error_code& result)
                           {
                               ec = result;
                               done = true;
                           });
    runUntil(done);

    // We don't want any other connection
    error_code ignored;
    acceptor_.close(ignored);

    if (ec)
    {
        last_error_ = ec.value();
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
        asio::post(io_, [this]() { closeNow(); });
        return true;
    }

    return closeNow();
}

bool PlatformSocket::closeNow()
{
    error_code ec;
    error_code ignored;
    socket_.close(ec);
    acceptor_.close(ignored);

    // Let the handlers of the operations that have just been cancelled complete
    io_.restart();
    io_.poll();
    wait_pending_ = false;
    readable_ = false;
    write_wait_pending_ = false;
    writable_ = false;

    if (ec)
    {
        last_error_ = ec.value();
        return false;
    }

    return true;
}

bool PlatformSocket::shutdown(PlatformSocket::ShutdownDirection direction)
{
    if (! isSocketThread())
    {
        asio::post(io_, [this, direction]() { shutdown(direction); });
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
    socket_.shutdown(type, ec);
    if (ec)
    {
        last_error_ = ec.value();
        return false;
    }

    return true;
}

void PlatformSocket::flush()
{
    std::vector<char> buffer(4096);
    error_code ec;

    std::size_t available = socket_.available(ec);
    while (! ec && available > 0)
    {
        const std::size_t read = socket_.read_some(asio::buffer(buffer.data(), std::min(available, buffer.size())), ec);
        if (ec)
        {
            break;
        }
        available -= std::min(available, read);
        if (available == 0)
        {
            available = socket_.available(ec);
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
        const std::size_t sent = socket_.write_some(asio::buffer(data + written, size - written), ec);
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
            last_error_ = ec.value();
            return -1;
        }
    }

    return static_cast<socket_size>(written);
}

void PlatformSocket::startWaitsForWriting()
{
    if (! write_wait_pending_)
    {
        write_wait_pending_ = true;
        writable_ = false;
        socket_.async_wait(tcp::socket::wait_write,
                           [this](const error_code& ec)
                           {
                               write_wait_pending_ = false;
                               writable_ = ec != asio::error::operation_aborted;
                           });
    }
    if (receive_handler_ && ! wait_pending_)
    {
        wait_pending_ = true;
        readable_ = false;
        socket_.async_wait(tcp::socket::wait_read,
                           [this](const error_code& ec)
                           {
                               wait_pending_ = false;
                               readable_ = ec != asio::error::operation_aborted;
                           });
    }
}

bool PlatformSocket::waitWritable()
{
    if (! socket_.is_open())
    {
        return false;
    }

    if (receive_handler_ && isReadableNow())
    {
        readable_ = false;
        receive_handler_();
        return true; // Try to send again
    }

    // The wait is limited, as a safety net in case an event would be missed
    io_.restart();
    io_.run_one_for(std::chrono::milliseconds(100));

    writable_ = false;
    if (receive_handler_ && readable_)
    {
        readable_ = false;
        if (isReadableNow())
        {
            receive_handler_();
        }
    }

    return socket_.is_open();
}

void PlatformSocket::prepareConnectedSocket()
{
    error_code ignored;
    // The messages are sent as a whole, we don't want them to wait for anything
    socket_.set_option(tcp::no_delay(true), ignored);
    // All the waits are done by us, so that the thread never blocks on something that may take a long time
    socket_.non_blocking(true, ignored);
}

socket_size PlatformSocket::readExact(char* output, std::size_t size)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(receive_timeout_);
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
        received += socket_.read_some(asio::buffer(output + received, size - received), ec);
        if (ec && ec != asio::error::would_block && ec != asio::error::try_again)
        {
            last_error_ = ec.value();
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

    if (! waitReadable(receive_timeout_, false))
    {
        return 0;
    }

    error_code ec;
    const std::size_t received = socket_.read_some(asio::buffer(output, size), ec);
    if (ec == asio::error::would_block || ec == asio::error::try_again)
    {
        return 0;
    }
    if (ec)
    {
        last_error_ = ec.value();
        return -1;
    }

    return static_cast<socket_size>(received);
}

bool PlatformSocket::setReceiveTimeout(int timeout)
{
    receive_timeout_ = timeout;
    return true;
}

void PlatformSocket::setReceiveHandler(const std::function<void()>& handler)
{
    receive_handler_ = handler;
}

bool PlatformSocket::waitForReadable(int timeout)
{
    return waitReadable(timeout, true);
}

bool PlatformSocket::isReadableNow()
{
    char byte;
    error_code ec;
    socket_.receive(asio::buffer(&byte, 1), tcp::socket::message_peek, ec);
    return ec != asio::error::would_block && ec != asio::error::try_again;
}

bool PlatformSocket::waitReadable(int timeout, bool interruptible)
{
    if (! socket_.is_open())
    {
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);

    while (true)
    {
        if (isReadableNow())
        {
            readable_ = false;
            return true;
        }

        // A wake-up request received while we were busy (e.g. sending) is not lost
        if (interruptible && wake_requested_.exchange(false))
        {
            return false;
        }

        if (! wait_pending_)
        {
            wait_pending_ = true;
            readable_ = false;
            socket_.async_wait(tcp::socket::wait_read,
                               [this](const error_code& ec)
                               {
                                   wait_pending_ = false;
                                   // On errors we also report that the socket is readable, so that the error is handled by the reading method
                                   readable_ = ec != asio::error::operation_aborted;
                               });
        }

        // What may have arrived since the first check is not notified if it was before the operation above was started
        if (isReadableNow())
        {
            readable_ = false;
            return true;
        }

        const auto remaining = std::max(deadline - std::chrono::steady_clock::now(), std::chrono::steady_clock::duration::zero());
        io_.restart();
        const std::size_t handled = io_.run_one_for(remaining);

        if (readable_)
        {
            readable_ = false;
            if (isReadableNow())
            {
                return true;
            }
            // Spurious event, e.g. for something that has been read in the meantime
        }

        if (handled == 0 || ! socket_.is_open())
        {
            // Timeout
            return false;
        }

        if (interruptible)
        {
            // Woken up, or spurious event
            wake_requested_.exchange(false);
            return false;
        }
    }
}

void PlatformSocket::wake()
{
    wake_requested_ = true;

    // A single pending operation is enough, however many messages are sent in the meantime
    if (! wake_pending_.exchange(true))
    {
        asio::post(io_, [this]() { wake_pending_ = false; });
    }
}

void PlatformSocket::runUntil(const bool& done)
{
    while (! done)
    {
        io_.restart();
        if (io_.run_one() == 0)
        {
            break;
        }
    }
}

int PlatformSocket::getNativeErrorCode()
{
    return last_error_;
}
