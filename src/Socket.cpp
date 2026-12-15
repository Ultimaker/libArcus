// Copyright (c) 2022 Ultimaker B.V.
// libArcus is released under the terms of the LGPLv3 or higher.

#include "Arcus/Socket.h"
#include "Socket_p.h"

#include <algorithm>

using namespace Arcus;

Socket::Socket() : d(new Private)
{
}

Socket::~Socket()
{
    if (d->thread)
    {
        if (d->state != SocketState::Closed || d->state != SocketState::Error)
        {
            close();
        }
        delete d->thread;
    }

    for (SocketListener* listener : d->listeners)
    {
        /* If deleting the socket listener while another thread is reporting an
         * error due to closing the socket, deleting the listener causes another
         * error to report and this causes an infinite loop. Making sure the
         * listener is dysfunctional before deleting it prevents this. */
        listener->_socket = nullptr;

        delete listener;
    }
}

SocketState Socket::getState() const
{
    return d->state;
}

Error Socket::getLastError() const
{
    return d->last_error;
}

void Socket::clearError()
{
    d->last_error = Error();
}

bool Socket::registerMessageType(const google::protobuf::Message* message_type)
{
    if (d->state != SocketState::Initial)
    {
        d->error(ErrorCode::InvalidStateError, "Socket is not in initial state");
        return false;
    }

    return d->message_types.registerMessageType(message_type);
}

bool Socket::registerAllMessageTypes(const std::string& file_name)
{
    if (file_name.empty())
    {
        d->error(ErrorCode::MessageRegistrationFailedError, "Empty file name");
        return false;
    }

    if (d->state != SocketState::Initial)
    {
        d->error(ErrorCode::MessageRegistrationFailedError, "Socket is not in initial state");
        return false;
    }

    if (! d->message_types.registerAllMessageTypes(file_name))
    {
        d->error(ErrorCode::MessageRegistrationFailedError, d->message_types.getErrorMessages());
        return false;
    }

    return true;
}

void Socket::dumpMessageTypes()
{
    d->message_types.dumpMessageTypes();
}

void Socket::addListener(SocketListener* listener)
{
    if (d->state != SocketState::Initial)
    {
        d->error(ErrorCode::InvalidStateError, "Socket is not in initial state");
        return;
    }

    listener->setSocket(this);
    d->listeners.push_back(listener);
}

void Socket::removeListener(SocketListener* listener)
{
    if (d->state != SocketState::Initial)
    {
        d->error(ErrorCode::InvalidStateError, "Socket is not in initial state");
        return;
    }

    auto itr = std::find(d->listeners.begin(), d->listeners.end(), listener);
    d->listeners.erase(itr);
}

void Socket::connect(const std::string& address, uint16_t port)
{
    if (d->state != SocketState::Initial || d->thread != nullptr)
    {
        d->error(ErrorCode::InvalidStateError, "Socket is not in initial state");
        return;
    }

    d->address = address;
    d->port = port;
    d->thread = new std::thread([&]() { d->run(); });
    d->next_state = SocketState::Connecting;
}

void Socket::reset()
{
    if (d->state != SocketState::Closed && d->state != SocketState::Error)
    {
        d->error(ErrorCode::InvalidStateError, "Socket is not in closed or error state");
        return;
    }

    if (d->thread)
    {
        d->thread->join();
        d->thread = nullptr;
    }

    d->state = SocketState::Initial;
    d->next_state = SocketState::Initial;
    clearError();
}

void Socket::listen(const std::string& address, uint16_t port)
{
    if (d->state != SocketState::Initial || d->thread != nullptr)
    {
        d->error(ErrorCode::InvalidStateError, "Socket is not in initial state");
        return;
    }

    d->address = address;
    d->port = port;
    d->thread = new std::thread([&]() { d->run(); });
    d->next_state = SocketState::Opening;
}

void Socket::close()
{
    if (d->state == SocketState::Initial)
    {
        d->error(ErrorCode::InvalidStateError, "Cannot close a socket in initial state");
        return;
    }

    if (d->state == SocketState::Closed || d->state == SocketState::Error)
    {
        // Silently ignore this, as calling close on an already closed socket should be fine.
        d->state = SocketState::Closed;

        // The thread has ended (or is just about to), but it has to be joined, otherwise destroying the thread object
        // when the socket is destroyed terminates the application. This is the case when the other side has closed first.
        if (d->thread && d->thread->joinable() && d->thread->get_id() != std::this_thread::get_id())
        {
            d->thread->join();
            delete d->thread;
            d->thread = nullptr;
        }

        d->notifyReceivers();
        return;
    }

    if (d->state == SocketState::Connected)
    {
        // Make the socket request close.
        d->next_state = SocketState::Closing;
        d->platform_socket.wake();

        // Wait with closing until we properly clear the send queue.
        while (d->state == SocketState::Closing)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    else
    {
        // We are still in an unconnected state but want to abort any connection
        // attempt. So disable any communication on the socket to make sure calls
        // like accept() exit, then close the socket.
        d->platform_socket.shutdown(PlatformSocket::ShutdownDirection::ShutdownBoth);
        d->platform_socket.close();
        d->next_state = SocketState::Closed;
    }

    if (d->thread)
    {
        d->thread->join();
        delete d->thread;
        d->thread = nullptr;
    }

    // Notify all in case of closing because the waiting threads need to know
    // that this socket has been closed and they should not wait any more.
    d->notifyReceivers();
}

bool Socket::sendMessage(MessagePtr message)
{
    if (! message)
    {
        d->error(ErrorCode::InvalidMessageError, "Message cannot be nullptr");
        return false;
    }

    if (message->ByteSizeLong() > Private::message_size_maximum)
    {
        d->error(ErrorCode::MessageTooBigError, "Message is too big to be sent");
        return false;
    }

    std::lock_guard<std::mutex> lock(d->sendQueueMutex);
    d->sendQueue.push_back(message);

    // Make sure the message is sent right now, and not after the socket thread has finished waiting for incoming data
    d->platform_socket.wake();
    return true;
}

MessagePtr Socket::takeNextMessage()
{
    std::unique_lock<std::mutex> lk(d->receiveQueueMutexBlock);

    // Take the next message in the receive queue if available.
    {
        std::lock_guard<std::mutex> lock(d->receiveQueueMutex);
        if (d->receiveQueue.size() > 0)
        {
            MessagePtr next = d->receiveQueue.front();
            d->receiveQueue.pop_front();
            return next;
        }
    }

    // Nothing will ever be received if the socket is closed
    if (d->state == SocketState::Closed || d->state == SocketState::Error)
    {
        return nullptr;
    }

    // For a blocking call, wait until the receive queue available signal gets triggered and fetch the first message
    // in the receive queue.
    // Note that wait causes the current thread to block until the condition variable is notified or a spurious wakeup
    // occurs, optionally looping until some predicate is satisfied. See https://en.cppreference.com/w/cpp/thread/condition_variable/wait
    d->message_received_condition_variable.wait(lk);

    // Only continue to fetch the next message if the socket is still operating normally.
    bool continue_to_take_next = d->state != SocketState::Closed && d->state != SocketState::Error;

    lk.unlock();

    MessagePtr result; // null by default
    if (continue_to_take_next)
    {
        result = takeNextMessage();
    }
    return result;
}

MessagePtr Arcus::Socket::createMessage(const std::string& type)
{
    return d->message_types.createMessage(type);
}
