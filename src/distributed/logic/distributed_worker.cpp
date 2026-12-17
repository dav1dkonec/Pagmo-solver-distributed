#include "distributed_worker.h"

#include "logger_init.h"

#include <chrono>
#include <cstdint>
#include <format>
#include <iostream>
#include <unordered_set>

#include "defines.h"
#include "fitness_order.h"
#include "stop_tracker.h"
#include "udp_dll_wrapper.h"
#include "vector_deserialize.h"
#include "pagmo/algorithms/gaco.hpp"
#include "pagmo/bfe.hpp"

namespace
{
    uint64_t elapsed_ms(const std::chrono::steady_clock::time_point start)
    {
        const auto delta = std::chrono::steady_clock::now() - start;
        return std::chrono::duration_cast<std::chrono::milliseconds>(delta).count();
    }

    // Reported to the controller, which plans the node by it
    unsigned detected_core_count()
    {
        const unsigned cores = std::thread::hardware_concurrency();
        if (cores > 0)
        {
            return cores;
        }

        dist_logger()->debug("Assuming 8 cores (cannot detect core count)");
        return 8;
    }

    // A node lacking a component the problem needs computes NaN, so it re-evaluates one individual
    // the unit brought with a finite fitness before evolving; once per blob, as that costs one
    // evaluation. Runs on the worker thread only.
    void verify_node_evaluates(pagmo::population& pop)
    {
        auto* wrapper = pop.get_problem().extract<udp_dll_wrapper>();
        if (!wrapper)
        {
            return;
        }

        wrapper->check_ready();

        static std::unordered_set<std::string> verifiedBlobs;
        const std::string blobKey = wrapper->required_blob_key();
        if (!blobKey.empty() && verifiedBlobs.contains(blobKey))
        {
            return;
        }

        for (size_t i = 0; i < pop.size(); ++i)
        {
            const auto& carried = pop.get_f()[i];
            if (!all_finite(carried))
            {
                continue;
            }

            // Not through pop's problem: the tracker is not armed yet, and this is no search
            const auto here = wrapper->fitness(pop.get_x()[i]);
            if (!all_finite(here))
            {
                throw std::runtime_error(std::format("the problem evaluates to {} here, the unit carries {} "
                                                     "for the same individual; a component it needs is "
                                                     "likely missing on this node", here.at(0), carried.at(0)));
            }

            // Both values in full, so nodes of different platforms can be compared
            dist_logger()->info("Node check passed: {:.17g} here, the unit carries {:.17g}", here.at(0), carried.at(0));
            verifiedBlobs.insert(blobKey);
            return;
        }
    }

    // Arms the tracker on pop's problem; the copies the unit evolves share it
    std::shared_ptr<stop_tracker> track_stopping(pagmo::population& pop, const double epsilon,
                                                 const size_t windowGenerations)
    {
        auto* wrapper = pop.get_problem().extract<udp_dll_wrapper>();
        if (windowGenerations == 0 || pop.size() == 0 || !wrapper)
        {
            return {};
        }

        // Progress is measured against the individuals the unit starts from, and re-evaluating
        // them is not counted as search
        auto tracker = std::make_shared<stop_tracker>(progress_measure{pop.get_problem().get_nobj(), pop.get_f()},
                                                      windowGenerations * pop.size(), epsilon, pop.get_x());
        wrapper->set_stop_tracker(tracker);
        return tracker;
    }

    void report_stopping(work_container& results, const std::shared_ptr<stop_tracker>& tracker)
    {
        if (tracker)
        {
            const auto point = tracker->result();
            results.evaluations = point.evaluations;
            results.stopEvaluation = point.stopEvaluation;
            results.stopTimeMs = point.stopTimeMs;
            results.converged = point.converged;
        }
    }
}

//#####################################################################################
//# Handling of socket messages
//#####################################################################################

void distributed_worker::_handle_Worker_Socket_Msg()
{
    auto [type, binary] = _workerSocket.receive();

    dist_logger()->trace("[{}] from controller", static_cast<int>(type));

    switch (type)
    {
    case MsgType::ALLOCATE_WORK:
        {
            // Do not deserialize here, because it can possibly create an instance of udp_dll_wrapper,
            // which blocks the thread by calling socket.receive in get_dll_from_controller().
            _start_worker_thread(binary);
        }
        break;
    case MsgType::DLL_BINARY:
        // Controller has responded to Worker thread's GET_DLL message.
        // This means we need to forward this to the worker thread via the thread socket
        _threadSocket.send("worker_dll_handler", MsgType::DLL_BINARY, binary);
        break;

    case MsgType::BLOB_BINARY:
        _threadSocket.send("worker_blob_handler", MsgType::BLOB_BINARY, binary);
        break;

    case MsgType::RESEND_RESULTS:
        // Still computing means the result has not been sent yet and will arrive on its own
        if (!_workerThread.joinable() && !_lastResults.empty())
        {
            dist_logger()->info("Resending the last result after a reconnect");
            _workerSocket.send(MsgType::WORK_RESULTS, _lastResults);
        }
        break;

    default:
        dist_logger()->warn("WARNING: controller sent unhandled message type: {}", static_cast<int>(type));
    }
}

void distributed_worker::_handle_Thread_Socket_Msg()
{
    auto [senderId, type, binary] = _threadSocket.receive();

    switch (type)
    {
    case MsgType::WORK_RESULTS:
        // The standard execution path - worker thread completed work and returned results
        _workerThread.join();
        _lastResults = binary;
        _workerSocket.send(MsgType::WORK_RESULTS, binary);
        break;

    case MsgType::WORK_FAILED:
        // Thread gave up on the unit, hand it back for reallocation
        _workerThread.join();
        _workerSocket.send(MsgType::WORK_FAILED, binary);
        break;

    case MsgType::GET_DLL:
        // Worker thread requests a DLL, which needs to be obtained from the controller.
        // This happens if the DLL is not available locally via udp_registry.
        // We thus forward it via workerSocket to controller, so it can process this request and respond with DLL_BINARY.
        _workerSocket.send(MsgType::GET_DLL, binary);
        break;

    case MsgType::GET_BLOB:
        // Same relay as GET_DLL, for a payload the UDP needs but does not carry itself.
        _workerSocket.send(MsgType::GET_BLOB, binary);
        break;

    case MsgType::PUT_DLL:
        // Relay in the opposite direction: our build goes into the controller's catalogue
        _workerSocket.send(MsgType::PUT_DLL, binary);
        break;

    default:
        dist_logger()->warn("WARNING: worker thread socket sent unhandled message type: {}", static_cast<int>(type));
    }
}

//#####################################################################################
//# Worker logic
//#####################################################################################

void distributed_worker::_evolve_unit(const pagmo::algorithm& algo, pagmo::population& pop, const double stopEpsilon,
                                      const size_t stopWindowGenerations)
{
    dist_logger()->debug("Work unit started");

    distributed::dealer_socket output{this->_ctx};
    output.set_routing_id("worker_main");
    output.connect("inproc://thread_socket");

    dist_logger()->debug("Running algorithm: {}", algo.get_name());
    dist_logger()->debug("Population size: {}", pop.size());

    // One population leaves the other cores to the batch evaluation, where the algorithm has one
    pagmo::algorithm parallel = algo;
    if (auto* gaco = parallel.extract<pagmo::gaco>())
    {
        gaco->set_bfe(pagmo::bfe{});
    }

    const auto tracker = track_stopping(pop, stopEpsilon, stopWindowGenerations);
    const auto evolveStart = std::chrono::steady_clock::now();
    const pagmo::population new_pop = parallel.evolve(pop);

    work_container results{algo, new_pop};
    results.evolveTimeMs = elapsed_ms(evolveStart);
    report_stopping(results, tracker);
    output.send(MsgType::WORK_RESULTS, results);
}

void distributed_worker::_start_worker_thread(const std::vector<std::byte>& workData)
{
    if (_workerThread.joinable())
    {
        // Assigning over a running thread calls std::terminate, so the unit is refused instead.
        // The controller is not meant to send one while this worker is busy.
        dist_logger()->critical("Refusing a work unit that arrived while the previous one is still running");
        return;
    }

    // New work means the controller has taken the previous result
    _lastResults.clear();

    // We start the new thread right here, any further blocking calls won't affect the main thread
    _workerThread = std::thread(
        [this, workData]()
        {
            try
            {
                // Deserialization loads the UDP library, so it can throw
                auto wct = vector_deserialize<work_container>(workData);

                verify_node_evaluates(wct.pop);
                _evolve_unit(wct.algo, wct.pop, wct.stopEpsilon, wct.stopWindowGenerations);
            }
            catch (const std::exception& e)
            {
                // An exception leaving this thread would terminate the process
                dist_logger()->critical("Worker thread failed with exception: {}", e.what());

                distributed::dealer_socket output{this->_ctx};
                output.set_routing_id("worker_main");
                output.connect("inproc://thread_socket");
                // The reason goes along, so the controller's log says why the node was dropped
                const std::string reason = e.what();
                const auto bytes = reinterpret_cast<const std::byte*>(reason.data());
                output.send(MsgType::WORK_FAILED, std::vector<std::byte>{bytes, bytes + reason.size()});
                return;
            }

            dist_logger()->debug("Worker thread finished. ");
        });
}

//#####################################################################################
//# Sockets setup & initialization
//#####################################################################################

distributed_worker::distributed_worker(const std::string& controllerAddress,
                                       const int heartbeatInterval,
                                       const int heartbeatTimeout,
                                       const int reconnectIvlMax,
                                       const std::filesystem::path& settingsFilePath) :
    _settings(settingsFilePath),
    _heartbeat_interval(heartbeatInterval),
    _heartbeat_timeout(heartbeatTimeout),
    _reconnect_ivl_max(reconnectIvlMax),
    _workerSocket(_ctx),
    _threadSocket(_ctx)
{
    // Set ping interval and ping timeout for the worker->controller socket
    _workerSocket.get_socket().set(zmq::sockopt::heartbeat_ivl, _heartbeat_interval);
    _workerSocket.get_socket().set(zmq::sockopt::heartbeat_timeout, _heartbeat_timeout);

    // Set maximal SYN packet intervals (for when controller is not reachable) exponentially increases to this value
    _workerSocket.get_socket().set(zmq::sockopt::reconnect_ivl_max, _reconnect_ivl_max);

    _workerSocket.get_socket().set(zmq::sockopt::maxmsgsize, Maximum_Message_Size);


    // Set hello message for controller (will be sent to controller every time worker connects or reconnects)
    int connectMsg = static_cast<int>(MsgType::WORKER_JOIN);
    _workerSocket.get_socket().set(zmq::sockopt::hello_msg, zmq::buffer(&connectMsg, sizeof(connectMsg)));

    // Poller callback - worker socket has message
    _poller.add(_workerSocket.get_socket(), zmq::event_flags::pollin,
                [this](zmq::event_flags e)
                {
                    _handle_Worker_Socket_Msg();
                });

    // Poller callback - thread socket has message
    _poller.add(_threadSocket.get_socket(), zmq::event_flags::pollin,
                [this](zmq::event_flags e)
                {
                    _handle_Thread_Socket_Msg();
                });

    // Thread socket always listens on this address
    _threadSocket.bind("inproc://thread_socket");

    // Configure the worker socket so it can communicate with the controller
    _workerId = _settings().workerId;
    _workerSocket.set_routing_id(_workerId);
    _workerSocket.connect(controllerAddress);

    // Queued until the connection is up, like the hello message above. The controller needs it to
    // size the first work unit of a node it has never measured.
    _workerSocket.send(MsgType::WORKER_INFO, worker_info_request{detected_core_count()});
}

void distributed_worker::client_loop()
{
    // One bad message is dropped; only the context shutdown (ETERM) leaves the loop
    try
    {
        // -1 means no poller timeout
        _poller.wait(std::chrono::milliseconds{-1});
    }
    catch (const zmq::error_t& e)
    {
        if (e.num() == ETERM)
            throw;
        dist_logger()->error("Worker dropped a message: {}", e.what());
    }
    catch (const std::exception& e)
    {
        dist_logger()->error("Worker dropped a message: {}", e.what());
    }
    catch (...)
    {
        dist_logger()->error("Worker dropped a message: unknown exception");
    }
}

void distributed_worker::run_client()
{
    _clientThread = std::thread([this]
    {
        try
        {
            for (;;)
                client_loop();
        }
        catch (const zmq::error_t&)
        {
            // ETERM from the destructor's context shutdown
        }
    });
}

distributed_worker::~distributed_worker()
{
    _settings.save();

    if (_clientThread.joinable())
    {
        // Ends the client thread's wait; its sockets are closed after the join, from this thread
        _ctx.shutdown();
        _clientThread.join();
    }
}

//#####################################################################################
//# Other public member functions
//#####################################################################################

void distributed_worker::put_dll_to_controller(const std::string& lib_name, const std::string& platform_tag,
                                               const std::vector<std::byte>& lib_file)
{
    distributed::dealer_socket socket{this->_ctx};
    socket.set_routing_id("worker_dll_publisher");
    socket.connect("inproc://thread_socket");

    socket.send(MsgType::PUT_DLL, put_dll_request{lib_name, platform_tag, lib_file});
}

std::optional<std::vector<std::byte>> distributed_worker::get_dll_from_controller(const std::string& lib_name)
{
    const auto myId = "worker_dll_handler";

    distributed::dealer_socket socket{this->_ctx};
    socket.set_routing_id(myId);
    socket.connect("inproc://thread_socket");

    // 1) Send the request
    socket.send(MsgType::GET_DLL, get_dll_request{lib_name, platform_tag()});

    // 2) Block until controller eventually replies with DLL_BINARY
    std::tuple<MsgType, std::vector<std::byte>> receivedData{};
    dist_logger()->debug("Worker waiting for DLL from controller... (Name: {})", lib_name);
    receivedData = socket.receive();
    while (std::get<0>(receivedData) != MsgType::DLL_BINARY)
    {
        dist_logger()->warn("Blocking until next message... Worker received incorrect reply to GET_DLL message: enum type:{}", static_cast<int>(std::get<0>(receivedData)));
        receivedData = socket.receive();
    }

    // 3) Return the file itself
    auto dbc = vector_deserialize<dll_binary_container>(std::get<1>(receivedData));

    return dbc.dll_file;
}

std::optional<std::vector<std::byte>> distributed_worker::get_blob_from_controller(const std::string& blob_key)
{
    const auto myId = "worker_blob_handler";

    distributed::dealer_socket socket{this->_ctx};
    socket.set_routing_id(myId);
    socket.connect("inproc://thread_socket");

    socket.send(MsgType::GET_BLOB, get_blob_request{blob_key});

    dist_logger()->debug("Worker waiting for blob from controller... (Key: {})", blob_key);
    auto receivedData = socket.receive();
    while (std::get<0>(receivedData) != MsgType::BLOB_BINARY)
    {
        dist_logger()->warn("Blocking until next message... Worker received incorrect reply to GET_BLOB message: enum type:{}", static_cast<int>(std::get<0>(receivedData)));
        receivedData = socket.receive();
    }

    return vector_deserialize<blob_binary_container>(std::get<1>(receivedData)).blob_data;
}
