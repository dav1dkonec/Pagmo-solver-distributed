#include "router_socket.h"

distributed::router_socket::router_socket(zmq::context_t& ctx) : server_socket(ctx, zmq::socket_type::router)
{
}

void distributed::router_socket::send(const std::string& receiverId, const MsgType type,
                                      const std::vector<std::byte>& serialized)
{
    const int typeInt = static_cast<int>(type);
    _socket.send(zmq::buffer(receiverId), zmq::send_flags::sndmore);
    _socket.send(zmq::buffer(&typeInt, sizeof(typeInt)), zmq::send_flags::sndmore);
    _socket.send(zmq::buffer(serialized), zmq::send_flags::none);
}

std::tuple<std::string, MsgType, std::vector<std::byte>> distributed::router_socket::receive()
{
    // Identity, type and, except for the ZeroMQ hello / disconnect messages, the payload
    const auto [msgType, frames] = receive_frames(1);

    return {frames[0].to_string(), msgType, frames.size() == 3 ? to_bytes(frames[2]) : std::vector<std::byte>{}};
}
