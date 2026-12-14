#include "dealer_socket.h"

distributed::dealer_socket::dealer_socket(zmq::context_t& ctx) : client_socket(ctx, zmq::socket_type::dealer)
{
}

void distributed::dealer_socket::send(const MsgType type, const std::vector<std::byte>& serialized)
{
    const int typeInt = static_cast<int>(type);
    _socket.send(zmq::buffer(&typeInt, sizeof(typeInt)), zmq::send_flags::sndmore);
    _socket.send(zmq::buffer(serialized), zmq::send_flags::none);
}

std::tuple<MsgType, std::vector<std::byte>> distributed::dealer_socket::receive()
{
    const auto [msgType, frames] = receive_frames(0);

    return {msgType, frames.size() == 2 ? to_bytes(frames[1]) : std::vector<std::byte>{}};
}

void distributed::dealer_socket::set_routing_id(const std::string& routingId)
{
    _socket.set(zmq::sockopt::routing_id, routingId);
}
