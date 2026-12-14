#pragma once
#include <tuple>

#include "zmq.hpp"
#include <pagmo/s11n.hpp>

#include "MsgType.h"

#include "vector_serialize.h"

namespace distributed
{
    class socket
    {
    protected:
        zmq::socket_t _socket;

        /**
         * Any socket can use this to serialize an object into byte vector.
         * @param payload Object that can be serialized
         * @return byte representation of this object
         */
        template <typename Serializable>
        static std::vector<std::byte> serialize_object(const Serializable& payload)
        {
            return vector_serialize<Serializable>(payload);
        }

        // Reads all frames of one message, so a malformed one cannot shift the frames of the next
        [[nodiscard]] std::tuple<MsgType, std::vector<zmq::message_t>> receive_frames(size_t typeIndex);

        [[nodiscard]] static std::vector<std::byte> to_bytes(const zmq::message_t& frame);

    public:
        virtual ~socket() = default;

        socket(zmq::context_t& ctx, zmq::socket_type type);

        void bind(const std::string& address);

        void connect(const std::string& address);

        [[nodiscard]] zmq::socket_t& get_socket();
    };
}
