#include "socket.h"

#include <cstring>
#include <stdexcept>
#include <string>

#include "zmq_addon.hpp"

distributed::socket::socket(zmq::context_t& ctx, zmq::socket_type type) : _socket(ctx, type)
{
}

void distributed::socket::bind(const std::string& address)
{
    _socket.bind(address);
}

void distributed::socket::connect(const std::string& address)
{
    _socket.connect(address);
}

zmq::socket_t& distributed::socket::get_socket()
{
    return _socket;
}

std::tuple<MsgType, std::vector<zmq::message_t>> distributed::socket::receive_frames(const size_t typeIndex)
{
    std::vector<zmq::message_t> frames;
    (void)zmq::recv_multipart(_socket, std::back_inserter(frames));

    // The type frame, then a payload frame unless ZeroMQ sent it (see MsgType)
    if (frames.size() <= typeIndex || frames[typeIndex].size() != sizeof(int))
        throw std::runtime_error("Received a message without a valid type frame");

    int type;
    std::memcpy(&type, frames[typeIndex].data(), sizeof(type));
    if (type < 0 || type > static_cast<int>(MsgType::RESEND_RESULTS))
        throw std::runtime_error("Received an unknown message type " + std::to_string(type));

    const auto msgType = static_cast<MsgType>(type);
    const size_t expected = typeIndex + (msgType == MsgType::WORKER_JOIN || msgType == MsgType::WORKER_LEAVE ? 1 : 2);
    if (frames.size() != expected)
        throw std::runtime_error("Received a message with " + std::to_string(frames.size()) + " frames, expected " +
                                 std::to_string(expected));

    return {msgType, std::move(frames)};
}

std::vector<std::byte> distributed::socket::to_bytes(const zmq::message_t& frame)
{
    const auto data = static_cast<const std::byte*>(frame.data());
    return {data, data + frame.size()};
}

