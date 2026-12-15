// Copyright (c) 2026 UltiMaker
// libArcus is released under the terms of the LGPLv3 or higher.

// Stress tests of the communication layer: real sockets over the loopback interface, with threads, many messages, big
// messages, and the many ways a connection can be closed or lost.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <google/protobuf/wrappers.pb.h>
#include <gtest/gtest.h>

#include "Arcus/Error.h"
#include "Arcus/Socket.h"
#include "Arcus/SocketListener.h"

namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Arcus::ErrorCode;
using Arcus::SocketState;
using google::protobuf::BytesValue;
using google::protobuf::UInt64Value;

constexpr auto kConnectTimeout = 15s;
constexpr auto kCloseTimeout = 15s;

/*
 * Run something in a separate thread and fail (instead of hanging) if it takes too long.
 */
bool completesWithin(std::chrono::milliseconds timeout, std::function<void()> function)
{
    auto promise = std::make_shared<std::promise<void>>();
    std::future<void> future = promise->get_future();
    std::thread(
        [promise, function = std::move(function)]()
        {
            function();
            promise->set_value();
        })
        .detach();
    return future.wait_for(timeout) == std::future_status::ready;
}

/*
 * Listener that records everything that happens on the socket.
 */
class RecordingListener : public Arcus::SocketListener
{
public:
    void stateChanged(SocketState state) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        states_.push_back(state);
        condition_.notify_all();
    }

    void messageReceived() override
    {
        ++received_notifications_;
    }

    void error(const Arcus::Error& error) override
    {
        if (error.getErrorCode() == ErrorCode::Debug)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        errors_.push_back(error.getErrorCode());
        condition_.notify_all();
    }

    bool waitForState(SocketState state, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, timeout, [&] { return std::find(states_.begin(), states_.end(), state) != states_.end(); });
    }

    bool waitForError(ErrorCode code, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, timeout, [&] { return std::find(errors_.begin(), errors_.end(), code) != errors_.end(); });
    }

    bool hasError(ErrorCode code)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::find(errors_.begin(), errors_.end(), code) != errors_.end();
    }

    std::vector<ErrorCode> errors()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return errors_;
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    std::vector<SocketState> states_;
    std::vector<ErrorCode> errors_;
    std::atomic<size_t> received_notifications_{ 0 };
};

/*
 * One end of a connection
 */
class Peer
{
public:
    Peer()
        : listener_(new RecordingListener) // Owned by the socket
    {
        socket.addListener(listener_);
        socket.registerMessageType(&BytesValue::default_instance());
        socket.registerMessageType(&UInt64Value::default_instance());
    }

    ~Peer()
    {
        close();
    }

    void close()
    {
        const SocketState state = socket.getState();
        if (state != SocketState::Initial && state != SocketState::Closed && state != SocketState::Error)
        {
            socket.close();
        }
    }

    RecordingListener& listener()
    {
        return *listener_;
    }

    Arcus::Socket socket;

private:
    RecordingListener* listener_;
};

uint16_t findFreePort()
{
    boost::asio::io_context io;
    boost::asio::ip::tcp::acceptor acceptor(io, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
    return acceptor.local_endpoint().port();
}

/*
 * A server and a client, that can be connected to each other.
 */
struct Pair
{
    std::unique_ptr<Peer> server;
    std::unique_ptr<Peer> client;
    uint16_t port{ 0 };

    // Start the server, and retry on another port in the unlikely case where someone has taken it in the meantime.
    bool listen()
    {
        for (int attempt = 0; attempt < 10; ++attempt)
        {
            server = std::make_unique<Peer>();
            port = findFreePort();
            server->socket.listen("127.0.0.1", port);
            if (server->listener().waitForState(SocketState::Listening, 5s))
            {
                return true;
            }
            server->close();
        }
        return false;
    }

    bool connect()
    {
        client = std::make_unique<Peer>();
        client->socket.connect("127.0.0.1", port);
        return client->listener().waitForState(SocketState::Connected, kConnectTimeout) && server->listener().waitForState(SocketState::Connected, kConnectTimeout);
    }

    bool open()
    {
        return listen() && connect();
    }
};

/*
 * Test messages: the first 8 bytes of the content are a sequence number, then there is a content that depends on it, so
 * that any corruption or mix-up of the messages is detected.
 */
uint8_t patternByte(uint64_t sequence, size_t index)
{
    return static_cast<uint8_t>((sequence * 131 + index * 7 + (index >> 8)) & 0xff);
}

Arcus::MessagePtr makeMessage(uint64_t sequence, size_t size)
{
    auto message = std::make_shared<BytesValue>();
    std::string& content = *message->mutable_value();
    content.resize(std::max<size_t>(size, 8));
    for (size_t i = 0; i < 8; ++i)
    {
        content[i] = static_cast<char>((sequence >> (8 * i)) & 0xff);
    }
    for (size_t i = 8; i < content.size(); ++i)
    {
        content[i] = static_cast<char>(patternByte(sequence, i));
    }
    return message;
}

/*
 * Check the message and return its sequence number, or -1 if it is not valid.
 */
int64_t checkMessage(const Arcus::MessagePtr& message, size_t expected_size = 0)
{
    const auto* bytes = dynamic_cast<const BytesValue*>(message.get());
    if (! bytes)
    {
        return -1;
    }
    const std::string& content = bytes->value();
    if (content.size() < 8 || (expected_size != 0 && content.size() != std::max<size_t>(expected_size, 8)))
    {
        return -1;
    }
    uint64_t sequence = 0;
    for (size_t i = 0; i < 8; ++i)
    {
        sequence |= static_cast<uint64_t>(static_cast<uint8_t>(content[i])) << (8 * i);
    }
    for (size_t i = 8; i < content.size(); ++i)
    {
        if (static_cast<uint8_t>(content[i]) != patternByte(sequence, i))
        {
            return -1;
        }
    }
    return static_cast<int64_t>(sequence);
}

/*
 * Takes the incoming messages of a peer in a separate thread, until the connection is closed.
 */
class Receiver
{
public:
    explicit Receiver(Peer& peer)
        : peer_(peer)
        , thread_(
              [this]
              {
                  while (Arcus::MessagePtr message = peer_.socket.takeNextMessage())
                  {
                      std::lock_guard<std::mutex> lock(mutex_);
                      messages_.push_back(std::move(message));
                      condition_.notify_all();
                  }
                  std::lock_guard<std::mutex> lock(mutex_);
                  finished_ = true;
                  condition_.notify_all();
              })
    {
    }

    ~Receiver()
    {
        peer_.close(); // Unblocks the thread
        thread_.join();
    }

    bool waitForCount(size_t count, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, timeout, [&] { return messages_.size() >= count; });
    }

    bool waitForEnd(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, timeout, [&] { return finished_; });
    }

    // Take what has been received so far
    std::vector<Arcus::MessagePtr> take()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::exchange(messages_, {});
    }

private:
    Peer& peer_;
    std::mutex mutex_;
    std::condition_variable condition_;
    std::vector<Arcus::MessagePtr> messages_;
    bool finished_{ false };
    std::thread thread_;
};

/*
 * A raw TCP client, to simulate bad or vanishing peers.
 */
class RawClient
{
public:
    explicit RawClient(uint16_t port)
        : socket_(io_)
    {
        socket_.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), port));
    }

    void send(const std::string& data)
    {
        boost::asio::write(socket_, boost::asio::buffer(data));
    }

    void abort()
    {
        boost::system::error_code ignored;
        socket_.set_option(boost::asio::socket_base::linger(true, 0), ignored); // Makes the connection be reset instead of closed gracefully
        socket_.close(ignored);
    }

    void close()
    {
        boost::system::error_code ignored;
        socket_.close(ignored);
    }

private:
    boost::asio::io_context io_;
    boost::asio::ip::tcp::socket socket_;
};

size_t randomSize(std::mt19937& random, size_t maximum)
{
    return std::uniform_int_distribution<size_t>(0, maximum)(random);
}
} // namespace

TEST(SocketStress, ConnectAndClose)
{
    Pair pair;
    ASSERT_TRUE(pair.open());

    pair.client->close();
    EXPECT_TRUE(pair.client->listener().waitForState(SocketState::Closed, kCloseTimeout));
    EXPECT_TRUE(pair.server->listener().waitForState(SocketState::Closed, kCloseTimeout));
    EXPECT_FALSE(pair.server->listener().hasError(ErrorCode::ConnectionResetError)) << "A clean close is not an error";
}

TEST(SocketStress, CloseFromServerSide)
{
    Pair pair;
    ASSERT_TRUE(pair.open());

    pair.server->close();
    EXPECT_TRUE(pair.server->listener().waitForState(SocketState::Closed, kCloseTimeout));
    EXPECT_TRUE(pair.client->listener().waitForState(SocketState::Closed, kCloseTimeout));
}

TEST(SocketStress, CloseWhileListening)
{
    Pair pair;
    ASSERT_TRUE(pair.listen());

    EXPECT_TRUE(completesWithin(10s, [&] { pair.server->close(); })) << "Closing a listening socket must not hang";
}

TEST(SocketStress, ConnectionRefused)
{
    const uint16_t port = findFreePort(); // Nobody is listening there
    Peer client;
    client.socket.connect("127.0.0.1", port);
    EXPECT_TRUE(client.listener().waitForError(ErrorCode::ConnectFailedError, 10s));
    EXPECT_TRUE(client.listener().waitForState(SocketState::Error, 10s));
}

TEST(SocketStress, BindFailsWhenPortIsUsed)
{
    Pair pair;
    ASSERT_TRUE(pair.listen());

    Peer other;
    other.socket.listen("127.0.0.1", pair.port);
    EXPECT_TRUE(other.listener().waitForError(ErrorCode::BindFailedError, 10s));
    EXPECT_TRUE(other.listener().waitForState(SocketState::Error, 10s));
}

TEST(SocketStress, BlockingTakeReturnsNullWhenClosed)
{
    Pair pair;
    ASSERT_TRUE(pair.open());

    std::promise<Arcus::MessagePtr> taken;
    std::thread taker([&] { taken.set_value(pair.client->socket.takeNextMessage()); });

    std::this_thread::sleep_for(200ms); // Let it block
    pair.server->close();

    auto future = taken.get_future();
    const bool unblocked = future.wait_for(kCloseTimeout) == std::future_status::ready;
    if (! unblocked)
    {
        pair.client->close();
    }
    taker.join();
    ASSERT_TRUE(unblocked) << "takeNextMessage() must return when the connection is closed";
    EXPECT_EQ(nullptr, future.get());
}

TEST(SocketStress, KeepAliveOnIdleConnection)
{
    Pair pair;
    ASSERT_TRUE(pair.open());
    Receiver server_receiver(*pair.server);

    std::this_thread::sleep_for(2500ms); // Several keep-alive periods
    EXPECT_EQ(SocketState::Connected, pair.client->socket.getState());
    EXPECT_EQ(SocketState::Connected, pair.server->socket.getState());

    ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(42, 100)));
    ASSERT_TRUE(server_receiver.waitForCount(1, 5s));
    EXPECT_EQ(42, checkMessage(server_receiver.take().front()));
}

TEST(SocketStress, EmptyMessages)
{
    // Messages without any content (e.g. a message that just says "go") are a special case on the wire
    Pair pair;
    ASSERT_TRUE(pair.open());
    Receiver receiver(*pair.server);

    constexpr size_t count = 1000;
    for (size_t i = 0; i < count; ++i)
    {
        ASSERT_TRUE(pair.client->socket.sendMessage(std::make_shared<UInt64Value>()));
    }

    ASSERT_TRUE(receiver.waitForCount(count, 30s));
    for (const auto& message : receiver.take())
    {
        EXPECT_NE(nullptr, dynamic_cast<const UInt64Value*>(message.get()));
    }
}

TEST(SocketStress, ManySmallMessagesInOrder)
{
    Pair pair;
    ASSERT_TRUE(pair.open());
    Receiver receiver(*pair.server);

    constexpr size_t count = 50000;
    std::mt19937 random(1);
    std::vector<size_t> sizes(count);
    for (size_t i = 0; i < count; ++i)
    {
        sizes[i] = randomSize(random, 64);
        ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(i, sizes[i])));
    }

    ASSERT_TRUE(receiver.waitForCount(count, 60s)) << "Not all the messages have been received";
    const auto messages = receiver.take();
    ASSERT_EQ(count, messages.size());
    for (size_t i = 0; i < count; ++i)
    {
        ASSERT_EQ(static_cast<int64_t>(i), checkMessage(messages[i], sizes[i])) << "Message " << i << " is corrupted or out of order";
    }
}

TEST(SocketStress, PingPongLatency)
{
    // Each message waits for its answer, so any delay in sending or receiving is multiplied
    Pair pair;
    ASSERT_TRUE(pair.open());

    std::atomic<bool> stop{ false };
    std::thread echo(
        [&]
        {
            while (Arcus::MessagePtr message = pair.server->socket.takeNextMessage())
            {
                pair.server->socket.sendMessage(message);
            }
            stop = true;
        });

    constexpr size_t count = 3000;
    const auto start = Clock::now();
    Clock::duration worst{};
    bool failed = false;
    for (size_t i = 0; i < count && ! failed; ++i)
    {
        const auto round_start = Clock::now();
        pair.client->socket.sendMessage(makeMessage(i, 100));
        Arcus::MessagePtr answer = pair.client->socket.takeNextMessage();
        if (! answer || checkMessage(answer, 100) != static_cast<int64_t>(i))
        {
            ADD_FAILURE() << "Wrong or missing answer for message " << i;
            failed = true;
        }
        worst = std::max(worst, Clock::now() - round_start);
    }
    const auto total = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start);

    pair.client->close();
    pair.server->close();
    echo.join();

    const double average_ms = total.count() / 1000.0 / count;
    std::cout << "[ INFO ] ping-pong: " << count << " round trips, average " << average_ms << " ms, worst "
              << std::chrono::duration_cast<std::chrono::microseconds>(worst).count() / 1000.0 << " ms" << std::endl;
    EXPECT_LT(average_ms, 50.0) << "The round trips are far too slow, the messages must be waiting for something";
}

TEST(SocketStress, NoStallAfterBursts)
{
    // A burst of messages is sent, and then nothing happens until the answer. If the receiving side misses the notification
    // of some data that arrived while it was busy, it only notices it when the next keep-alive arrives, 500 ms later.
    Pair pair;
    ASSERT_TRUE(pair.open());

    std::thread echo(
        [&]
        {
            size_t count = 0;
            while (Arcus::MessagePtr message = pair.server->socket.takeNextMessage())
            {
                if (++count % 20 == 0)
                {
                    pair.server->socket.sendMessage(makeMessage(count, 100)); // Answer to the burst
                }
            }
        });

    std::mt19937 random(6);
    Clock::duration worst{};
    for (size_t round = 0; round < 100; ++round)
    {
        const auto start = Clock::now();
        for (size_t i = 0; i < 20; ++i)
        {
            pair.client->socket.sendMessage(makeMessage(i, (i % 5 == 0) ? 100 * 1024 + randomSize(random, 1000) : randomSize(random, 300)));
        }
        Arcus::MessagePtr answer = pair.client->socket.takeNextMessage();
        ASSERT_NE(nullptr, answer) << "Round " << round;
        worst = std::max(worst, Clock::now() - start);
    }

    pair.client->close();
    pair.server->close();
    echo.join();

    const auto worst_ms = std::chrono::duration_cast<std::chrono::milliseconds>(worst).count();
    std::cout << "[ INFO ] bursts: worst round " << worst_ms << " ms" << std::endl;
    EXPECT_LT(worst_ms, 400) << "Some data was only noticed when the next keep-alive arrived";
}

TEST(SocketStress, MessageQueuedDuringLongSendIsNotDelayed)
{
    // A message queued while a very long send is in progress must be sent right after it, and not wait for the next event
    Pair pair;
    ASSERT_TRUE(pair.open());

    std::promise<Clock::time_point> big_received;
    std::promise<Clock::time_point> small_received;
    std::thread receiver(
        [&]
        {
            bool first = true;
            while (Arcus::MessagePtr message = pair.server->socket.takeNextMessage())
            {
                if (first)
                {
                    big_received.set_value(Clock::now());
                    first = false;
                }
                else
                {
                    small_received.set_value(Clock::now());
                    return;
                }
            }
        });

    ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(1, 192u * 1024 * 1024)));
    std::this_thread::sleep_for(20ms); // The big message is being sent
    ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(2, 100)));

    auto big = big_received.get_future();
    auto small = small_received.get_future();
    const bool received = big.wait_for(120s) == std::future_status::ready && small.wait_for(20s) == std::future_status::ready;
    if (! received)
    {
        pair.client->close();
        pair.server->close();
    }
    receiver.join();
    ASSERT_TRUE(received);

    const auto delay_ms = std::chrono::duration_cast<std::chrono::milliseconds>(small.get() - big.get()).count();
    std::cout << "[ INFO ] delay of the message queued during the long send: " << delay_ms << " ms" << std::endl;
    EXPECT_LT(delay_ms, 300) << "The message has been waiting for something after the long send";
}

TEST(SocketStress, BothDirectionsAtTheSameTime)
{
    Pair pair;
    ASSERT_TRUE(pair.open());
    Receiver client_receiver(*pair.client);
    Receiver server_receiver(*pair.server);

    constexpr size_t count = 20000;
    auto sender = [&](Peer& peer, unsigned seed)
    {
        std::mt19937 random(seed);
        for (size_t i = 0; i < count; ++i)
        {
            peer.socket.sendMessage(makeMessage(i, randomSize(random, 16 * 1024)));
        }
    };
    std::thread client_sender(sender, std::ref(*pair.client), 2);
    std::thread server_sender(sender, std::ref(*pair.server), 3);
    client_sender.join();
    server_sender.join();

    ASSERT_TRUE(server_receiver.waitForCount(count, 120s));
    ASSERT_TRUE(client_receiver.waitForCount(count, 120s));
    for (Receiver* receiver : { &server_receiver, &client_receiver })
    {
        const auto messages = receiver->take();
        ASSERT_EQ(count, messages.size());
        for (size_t i = 0; i < count; ++i)
        {
            ASSERT_EQ(static_cast<int64_t>(i), checkMessage(messages[i])) << "Message " << i << " is corrupted or out of order";
        }
    }
}

TEST(SocketStress, ManyThreadsSendingToTheSameSocket)
{
    Pair pair;
    ASSERT_TRUE(pair.open());
    Receiver receiver(*pair.server);

    constexpr size_t thread_count = 8;
    constexpr size_t count_per_thread = 5000;
    std::vector<std::thread> senders;
    for (size_t t = 0; t < thread_count; ++t)
    {
        senders.emplace_back(
            [&, t]
            {
                for (size_t i = 0; i < count_per_thread; ++i)
                {
                    pair.client->socket.sendMessage(makeMessage(t * 1000000 + i, 10 + (i % 200)));
                }
            });
    }
    for (auto& sender : senders)
    {
        sender.join();
    }

    ASSERT_TRUE(receiver.waitForCount(thread_count * count_per_thread, 120s));
    std::vector<int64_t> next(thread_count, 0);
    for (const auto& message : receiver.take())
    {
        const int64_t sequence = checkMessage(message);
        ASSERT_GE(sequence, 0) << "Corrupted message";
        const size_t t = static_cast<size_t>(sequence) / 1000000;
        ASSERT_LT(t, thread_count);
        ASSERT_EQ(next[t]++, sequence % 1000000) << "The messages of the thread " << t << " are out of order";
    }
    for (size_t t = 0; t < thread_count; ++t)
    {
        EXPECT_EQ(static_cast<int64_t>(count_per_thread), next[t]);
    }
}

TEST(SocketStress, MixedSizes)
{
    Pair pair;
    ASSERT_TRUE(pair.open());
    Receiver receiver(*pair.server);

    // Sizes around the likely buffer boundaries, and some bigger ones, mixed with tiny messages
    const std::vector<size_t> sizes = { 0, 1, 7, 8, 9, 1023, 1024, 4095, 4096, 4097, 65535, 65536, 65537, 1 << 20, (1 << 20) + 1, 4 << 20, 8 << 20 };
    std::mt19937 random(4);
    constexpr size_t count = 300;
    std::vector<size_t> sent_sizes;
    for (size_t i = 0; i < count; ++i)
    {
        const size_t size = (i % 3 == 0) ? sizes[random() % sizes.size()] : randomSize(random, 100);
        sent_sizes.push_back(size);
        ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(i, size)));
    }

    ASSERT_TRUE(receiver.waitForCount(count, 120s));
    const auto messages = receiver.take();
    for (size_t i = 0; i < count; ++i)
    {
        ASSERT_EQ(static_cast<int64_t>(i), checkMessage(messages[i], sent_sizes[i])) << "Message " << i << " is corrupted or out of order";
    }
}

TEST(SocketStress, VeryLargeMessageClientToServer)
{
    Pair pair;
    ASSERT_TRUE(pair.open());
    Receiver receiver(*pair.server);

    constexpr size_t size = 128u * 1024 * 1024;
    ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(7, size)));
    ASSERT_TRUE(receiver.waitForCount(1, 120s));
    EXPECT_EQ(7, checkMessage(receiver.take().front(), size));
}

TEST(SocketStress, VeryLargeMessageServerToClient)
{
    Pair pair;
    ASSERT_TRUE(pair.open());
    Receiver receiver(*pair.client);

    constexpr size_t size = 128u * 1024 * 1024;
    ASSERT_TRUE(pair.server->socket.sendMessage(makeMessage(9, size)));
    ASSERT_TRUE(receiver.waitForCount(1, 120s));
    EXPECT_EQ(9, checkMessage(receiver.take().front(), size));
}

TEST(SocketStress, LargeMessagesBackToBack)
{
    Pair pair;
    ASSERT_TRUE(pair.open());
    Receiver receiver(*pair.server);

    constexpr size_t size = 32u * 1024 * 1024;
    constexpr size_t count = 4;
    for (size_t i = 0; i < count; ++i)
    {
        ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(i, size)));
    }
    ASSERT_TRUE(receiver.waitForCount(count, 120s));
    const auto messages = receiver.take();
    for (size_t i = 0; i < count; ++i)
    {
        EXPECT_EQ(static_cast<int64_t>(i), checkMessage(messages[i], size));
    }
}

TEST(SocketStress, MessagesSentBeforeConnecting)
{
    // The messages are queued until the connection is there
    Pair pair;
    ASSERT_TRUE(pair.listen());
    pair.client = std::make_unique<Peer>();

    constexpr size_t count = 100;
    // Some of the messages are sent before even trying to connect, the others while the connection is being made
    for (size_t i = 0; i < count / 2; ++i)
    {
        ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(i, 50)));
    }
    pair.client->socket.connect("127.0.0.1", pair.port);
    for (size_t i = count / 2; i < count; ++i)
    {
        ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(i, 50)));
    }

    Receiver receiver(*pair.server);
    ASSERT_TRUE(receiver.waitForCount(count, 30s));
    const auto messages = receiver.take();
    for (size_t i = 0; i < count; ++i)
    {
        ASSERT_EQ(static_cast<int64_t>(i), checkMessage(messages[i], 50));
    }
}

TEST(SocketStress, QueuedMessagesAreDeliveredWhenClosing)
{
    Pair pair;
    ASSERT_TRUE(pair.open());

    constexpr size_t count = 2000;
    for (size_t i = 0; i < count; ++i)
    {
        ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(i, 300)));
    }
    ASSERT_TRUE(completesWithin(30s, [&] { pair.client->close(); }));

    // Everything that has been sent before closing must be there, and then there is the end of the connection
    size_t received = 0;
    ASSERT_TRUE(completesWithin(60s,
                                [&]
                                {
                                    while (Arcus::MessagePtr message = pair.server->socket.takeNextMessage())
                                    {
                                        EXPECT_EQ(static_cast<int64_t>(received), checkMessage(message, 300));
                                        ++received;
                                    }
                                }));
    EXPECT_EQ(count, received);
}

TEST(SocketStress, PeerVanishesAbruptly)
{
    Pair pair;
    ASSERT_TRUE(pair.listen());

    RawClient raw(pair.port);
    ASSERT_TRUE(pair.server->listener().waitForState(SocketState::Connected, kConnectTimeout));
    raw.abort();

    EXPECT_TRUE(pair.server->listener().waitForError(ErrorCode::ConnectionResetError, 10s));
    EXPECT_TRUE(pair.server->listener().waitForState(SocketState::Closed, 10s));
}

TEST(SocketStress, PeerClosesWithoutHandshake)
{
    Pair pair;
    ASSERT_TRUE(pair.listen());

    RawClient raw(pair.port);
    ASSERT_TRUE(pair.server->listener().waitForState(SocketState::Connected, kConnectTimeout));
    raw.close();

    EXPECT_TRUE(pair.server->listener().waitForState(SocketState::Closed, 10s));
}

TEST(SocketStress, GarbageIsReportedAndSurvived)
{
    Pair pair;
    ASSERT_TRUE(pair.listen());

    RawClient raw(pair.port);
    ASSERT_TRUE(pair.server->listener().waitForState(SocketState::Connected, kConnectTimeout));
    raw.send(std::string(64, 'x'));

    EXPECT_TRUE(pair.server->listener().waitForError(ErrorCode::ReceiveFailedError, 10s));
    EXPECT_EQ(SocketState::Connected, pair.server->socket.getState());

    raw.close();
    EXPECT_TRUE(pair.server->listener().waitForState(SocketState::Closed, 10s));
}

TEST(SocketStress, RepeatedConnectAndDisconnect)
{
    for (int cycle = 0; cycle < 30; ++cycle)
    {
        Pair pair;
        ASSERT_TRUE(pair.open()) << "Cycle " << cycle;
        {
            Receiver receiver(*pair.server);
            for (size_t i = 0; i < 10; ++i)
            {
                ASSERT_TRUE(pair.client->socket.sendMessage(makeMessage(i, 100)));
            }
            ASSERT_TRUE(receiver.waitForCount(10, 15s)) << "Cycle " << cycle;
        }
        // Alternate which side closes
        Peer& closer = (cycle % 2 == 0) ? *pair.client : *pair.server;
        Peer& other = (cycle % 2 == 0) ? *pair.server : *pair.client;
        ASSERT_TRUE(completesWithin(kCloseTimeout, [&] { closer.close(); })) << "Cycle " << cycle;
        EXPECT_TRUE(other.listener().waitForState(SocketState::Closed, kCloseTimeout)) << "Cycle " << cycle;
    }
}

TEST(SocketStress, SeveralConnectionsAtTheSameTime)
{
    constexpr size_t pair_count = 4;
    constexpr size_t count = 5000;

    std::vector<std::unique_ptr<Pair>> pairs;
    for (size_t p = 0; p < pair_count; ++p)
    {
        pairs.push_back(std::make_unique<Pair>());
        ASSERT_TRUE(pairs.back()->open());
    }

    std::vector<std::unique_ptr<Receiver>> receivers;
    for (auto& pair : pairs)
    {
        receivers.push_back(std::make_unique<Receiver>(*pair->server));
        receivers.push_back(std::make_unique<Receiver>(*pair->client));
    }

    std::vector<std::thread> senders;
    for (auto& pair : pairs)
    {
        for (Peer* peer : { pair->client.get(), pair->server.get() })
        {
            senders.emplace_back(
                [peer]
                {
                    std::mt19937 random(5);
                    for (size_t i = 0; i < count; ++i)
                    {
                        peer->socket.sendMessage(makeMessage(i, randomSize(random, 4096)));
                    }
                });
        }
    }
    for (auto& sender : senders)
    {
        sender.join();
    }

    for (auto& receiver : receivers)
    {
        ASSERT_TRUE(receiver->waitForCount(count, 120s));
        const auto messages = receiver->take();
        for (size_t i = 0; i < count; ++i)
        {
            ASSERT_EQ(static_cast<int64_t>(i), checkMessage(messages[i])) << "Message " << i << " is corrupted or out of order";
        }
    }
}
