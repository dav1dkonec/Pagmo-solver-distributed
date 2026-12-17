#include "distributed_controller.h"
#include "logger_init.h"

#include <algorithm>
#include <cmath>
#include <iostream>

#include "vector_deserialize.h"
#include "vector_istreambuf.h"
#include "udp_registry.h"
#include "blob_registry.h"

namespace
{
    // A node that hands back nothing finite computed nothing usable, however fast it was about it
    bool holds_any_finite_fitness(const pagmo::population& pop)
    {
        for (const auto& fitness : pop.get_f())
        {
            for (const double value : fitness)
            {
                if (std::isfinite(value))
                {
                    return true;
                }
            }
        }

        return false;
    }
}

//#####################################################################################
//# Handling of socket messages
//#####################################################################################

void distributed_controller::_handle_Workers_Socket_Msg()
{
    auto [workerId, type, binary] = _workersSocket.receive();

    dist_logger()->trace("[{}] from worker", static_cast<int>(type));

    switch (type)
    {
    case MsgType::WORKER_JOIN:
        if (_freeWorkersPool.contains(workerId))
            break;

        // A worker serving a unit is not in the free pool, so a rejoin must not hand it a second
        // unit. It keeps its own, and resends the result in case that was lost while it was away.
        if (_workAllocationMap.contains(workerId))
        {
            dist_logger()->info("Worker {} rejoined and keeps its unit", workerId);
            _departedWorkers.erase(workerId);
            _settings().workerInfo.worker_joined(workerId);
            _workersSocket.send(workerId, MsgType::RESEND_RESULTS);
            break;
        }

        dist_logger()->info("Worker {} joined", workerId);

        _settings().workerInfo.worker_joined(workerId);
        _add_free_worker(workerId);

        dist_logger()->debug("Free workers: {}", _freeWorkersPool.size());
        break;

    case MsgType::WORKER_LEAVE:
        {
            dist_logger()->info("Worker {} disconnected", workerId);

            _freeWorkersPool.erase(workerId);
            _settings().workerInfo.worker_left(workerId);

            // A busy worker keeps its unit for now: a heartbeat lost under load or a short network
            // outage looks the same as a dead node, and only a node that stays away loses it
            if (_workAllocationMap.contains(workerId))
            {
                _departedWorkers.insert_or_assign(workerId, std::chrono::steady_clock::now());
            }
        }
        break;
    case MsgType::WORK_RESULTS:
        {
            // A result resent after its unit was already taken back, or one that arrives twice.
            // at() would throw here and take the whole server thread down with it.
            if (!_workAllocationMap.contains(workerId))
            {
                dist_logger()->warn("Worker {} sent a result for a unit it no longer holds, ignored", workerId);
                break;
            }

            _departedWorkers.erase(workerId);

            // Write stats into the worker info repository
            const auto workResults = vector_deserialize<work_container>(binary);
            const auto& allocation = _workAllocationMap.at(workerId);

            if (!holds_any_finite_fitness(workResults.pop))
            {
                // Measured, this would credit the worker for being fast at producing nothing
                dist_logger()->warn("Worker {} returned no finite fitness at all, so the unit is "
                                    "handed to another node and left out of the measurements", workerId);

                const auto record = allocation;
                _freeWorkersPool.erase(workerId);
                _settings().workerInfo.worker_left(workerId);
                _workAllocationMap.erase(workerId);
                _allocate_island_work(record.islandId, record.workData);
                break;
            }

            const auto& algoName = allocation.algoName;
            const bool nodeSample = [&]
            {
                std::scoped_lock lock{_populationFreeGuard};
                return !_populationFree.contains(algoName);
            }();
            _settings().workerInfo.worker_finished_work(workerId, workResults.pop.size(), algoName,
                                                       workResults.evolveTimeMs, allocation.unitGenerations,
                                                       nodeSample);

            if (workResults.stopEvaluation != 0)
            {
                // Solvers spend evaluations outside generations too, so the share of the unit's
                // evaluations converts to generations better than dividing by the population
                const double stopGenerations = static_cast<double>(allocation.unitGenerations)
                    * static_cast<double>(workResults.stopEvaluation) / static_cast<double>(workResults.evaluations);
                dist_logger()->info("Worker {} {}: last significant improvement at {} of {} evaluations, "
                                    "{:.1f} of {} generations at {} individuals, {} ms", workerId,
                                    workResults.converged ? "converged" : "still improving", workResults.stopEvaluation,
                                    workResults.evaluations, stopGenerations, allocation.unitGenerations,
                                    workResults.pop.size(), workResults.stopTimeMs);
                // A unit still improving at its end needed more, which is filed as a censored sample
                _calibration().worker_stopped(workerId, algoName, workResults.pop.size(),
                                              stopGenerations, !workResults.converged);
            }
            else if (workResults.evaluations != 0)
            {
                dist_logger()->info("Worker {} made no significant improvement within {} evaluations", workerId,
                                    workResults.evaluations);
            }

            _settings.save();
            _calibration.save();

            // Pass results from worker to island
            _islandsSocket.send(allocation.islandId, MsgType::WORK_RESULTS, binary);

            // Remove this {workerId, record} work allocation
            _workAllocationMap.erase(workerId);
            // Add worker back into the free pool
            _add_free_worker(workerId);
        }
        break;

    case MsgType::WORKER_INFO:
        {
            const auto request = vector_deserialize<worker_info_request>(binary);
            _settings().workerInfo.worker_reported_cores(workerId, request.core_count);
            _settings.save();
        }
        break;

    case MsgType::WORK_FAILED:
        {
            // The reason is the worker's own text, so it is cut to a log line's length
            const std::string reason{reinterpret_cast<const char*>(binary.data()), std::min<size_t>(binary.size(), 500)};
            dist_logger()->warn("Worker {} could not serve its work unit: {}", workerId,
                                reason.empty() ? "no reason given" : reason);

            // Keep it out of the free pool: a worker that cannot run this problem at all would
            // just fail every unit it is handed
            _freeWorkersPool.erase(workerId);
            _settings().workerInfo.worker_left(workerId);
            _departedWorkers.erase(workerId);

            if (_workAllocationMap.contains(workerId))
            {
                // Copied, because the erase below invalidates the record
                const auto record = _workAllocationMap.at(workerId);
                _workAllocationMap.erase(workerId);
                _allocate_island_work(record.islandId, record.workData);
            }
        }
        break;

    case MsgType::GET_DLL:
        {
            // Deserialize the DLL request so we can get the name of this DLL
            const auto dll_request = vector_deserialize<get_dll_request>(binary);

            // Pick the build for the requester's platform, not ours; nullopt makes the worker fail
            // its unit, which the controller then reallocates
            const auto file = udp_registry::get().get_lib_as_file(dll_request.dll_name, dll_request.platform);
            if (!file.has_value())
            {
                dist_logger()->warn("No '{}' artifact catalogued for platform {}", dll_request.dll_name,
                                    dll_request.platform);
            }
            _workersSocket.send(workerId,
                                MsgType::DLL_BINARY,
                                dll_binary_container{dll_request.dll_name, file}
            );
        }
        break;

    case MsgType::PUT_DLL:
        {
            if (!_acceptPeerBuilds.load())
            {
                dist_logger()->info("Worker {} offered a build, peer builds are not accepted", workerId);
                break;
            }

            const auto request = vector_deserialize<put_dll_request>(binary);

            // The artifact is for a platform we cannot load, so it can only be taken on trust;
            // an entry we already serve is never replaced
            if (udp_registry::get().store_lib_for_platform(request.dll_name, request.platform, request.dll_file))
            {
                dist_logger()->info("Worker {} supplied '{}' for platform {}", workerId, request.dll_name,
                                    request.platform);
            }
        }
        break;

    case MsgType::GET_BLOB:
        {
            const auto request = vector_deserialize<get_blob_request>(binary);

            // lookup, not fetch: the controller is the origin, it must not call a provider
            _workersSocket.send(workerId,
                                MsgType::BLOB_BINARY,
                                blob_binary_container{request.blob_key, blob_registry::get().lookup(request.blob_key)}
            );
        }
        break;

    default:
        dist_logger()->warn("WARNING: {} sent unhandled message type: {}", workerId, static_cast<int>(type));
    }
}

void distributed_controller::_handle_Islands_Socket_Msg()
{
    auto [islandId, type, binary] = _islandsSocket.receive();
    dist_logger()->trace("[{}] from island", static_cast<int>(type));

    switch (type)
    {
    case MsgType::ALLOCATE_WORK:
        /*
         * Island Requested Work Allocation
         *
         * Allocate worker to this island if there are free workers,
         * otherwise put island into the _islandsWaitingForAlloc set
        */
        _allocate_island_work(islandId, binary);
        break;
    default:
        dist_logger()->warn("WARNING: {} sent unhandled message type: {}", islandId, static_cast<int>(type));
    }
}

//#####################################################################################
//# Controller data logic
//#####################################################################################

void distributed_controller::_allocate_island_work(const std::string& islandId, const std::vector<std::byte>& workData)
{
    if (_freeWorkersPool.empty())
    {
        _islandsWaitingForAlloc.emplace(islandId, workData);
        dist_logger()->info("Island {}is waiting for allocation", islandId);
    }
    else
    {
        _allocate_worker_to_island(islandId, workData);
    }
}

void distributed_controller::_allocate_worker_to_island(const std::string& islandId,
                                                        const std::vector<std::byte>& workData)
{
    const auto serializedData = vector_deserialize<work_container>(workData);
    const std::string preferredWorker = serializedData.preferredWorkerId;

    // By default we use the first free worker
    std::string workerId = *_freeWorkersPool.begin();
    // If the preferred worker is available in the free workers pool, use it instead
    if (_freeWorkersPool.contains(preferredWorker))
    {
        workerId = preferredWorker;
        dist_logger()->debug("Succesfully selected preferred worker");
    }

    // Erase this id, worker is no longer free, make a record for this allocation
    _freeWorkersPool.erase(workerId);
    _workAllocationMap.emplace(workerId, work_allocation_record{
                                   islandId, workData, serializedData.generationCount,
                                   serializedData.algo.get_name()
                               });

    dist_logger()->debug("{} has been allocated {}", islandId, workerId);

    // Write stats into the worker info repository
    _settings().workerInfo.worker_started_work(workerId);

    // Send data to the selected worker
    _workersSocket.send(workerId, MsgType::ALLOCATE_WORK, workData);
}

std::tuple<std::string, std::vector<std::byte>> distributed_controller::_pop_waiting_island()
{
    const auto islandRecord = _islandsWaitingForAlloc.begin();
    const std::string islandId = islandRecord->first;
    const std::vector<std::byte> workData = islandRecord->second;

    _islandsWaitingForAlloc.erase(islandRecord);
    return {islandId, workData};
}

void distributed_controller::_add_free_worker(const std::string& workerId)
{
    /*
     * A worker is free (joined or finished work)
     *
     * If there are islands waiting for allocation, allocate worker to one of them,
     * otherwise save worker ID into the free workers pool
    */
    _freeWorkersPool.emplace(workerId);

    if (!_islandsWaitingForAlloc.empty())
    {
        const auto [islandId, workData] = _pop_waiting_island();
        _allocate_worker_to_island(islandId, workData);
    }
}

//#####################################################################################
//# Sockets setup & initialization
//#####################################################################################

distributed_controller::distributed_controller(const std::string& controllerAddress,
                                               const int heartbeatInterval,
                                               const int heartbeatTimeout,
                                               const int reconnectIvlMax,
                                               const std::filesystem::path& settingsFilePath) :
    _heartbeat_interval(heartbeatInterval),
    _heartbeat_timeout(heartbeatTimeout),
    _reconnect_ivl_max(reconnectIvlMax),
    _workersSocket{_ctx},
    _islandsSocket{_ctx},
    _settings{settingsFilePath, false},
    _calibration{settingsFilePath.parent_path() / "controller_calibration.xml", false}
{
    // Set ping interval and ping timeout for the controller->workers socket
    _workersSocket.get_socket().set(zmq::sockopt::heartbeat_ivl, _heartbeat_interval);
    _workersSocket.get_socket().set(zmq::sockopt::heartbeat_timeout, _heartbeat_timeout);

    // TCP SYN max interval
    _workersSocket.get_socket().set(zmq::sockopt::reconnect_ivl_max, _reconnect_ivl_max);

    _workersSocket.get_socket().set(zmq::sockopt::maxmsgsize, Maximum_Message_Size);

    // Set disconnect message for workers (will be sent to us if worker is disconnected)
    int disconnectMsg = static_cast<int>(MsgType::WORKER_LEAVE);
    _workersSocket.get_socket().set(zmq::sockopt::disconnect_msg, zmq::buffer(&disconnectMsg, sizeof(disconnectMsg)));

    _poller.add(_workersSocket.get_socket(), zmq::event_flags::pollin,
                [this](zmq::event_flags e)
                {
                    _handle_Workers_Socket_Msg();
                });

    _poller.add(_islandsSocket.get_socket(), zmq::event_flags::pollin,
                [this](zmq::event_flags e)
                {
                    _handle_Islands_Socket_Msg();
                });

    try
    {
        _workersSocket.bind(controllerAddress);
    }
    catch (const std::exception& e)
    {
        dist_logger()->error("Socket failed to bind to address {} due to the following error: {}", controllerAddress,
                           e.what());
        dist_logger()->error("Check if this port isn't already in use");
        throw;
    }

    // Possibly define the ipc:// address as some global constant? Make the address unique per process so we can run multiple controllers?
    _islandsSocket.bind("ipc://distributed_controller_islands_socket");
}

void distributed_controller::_expire_departed_workers()
{
    const auto now = std::chrono::steady_clock::now();
    const std::chrono::milliseconds timeout{_rejoinTimeoutMs.load()};

    for (auto departed = _departedWorkers.begin(); departed != _departedWorkers.end();)
    {
        if (now - departed->second < timeout)
        {
            ++departed;
            continue;
        }

        const std::string workerId = departed->first;
        departed = _departedWorkers.erase(departed);

        if (_workAllocationMap.contains(workerId))
        {
            dist_logger()->info("Worker {} did not rejoin in time, its unit goes to another node", workerId);
            // Copied, because the erase below invalidates the record
            const auto record = _workAllocationMap.at(workerId);
            _workAllocationMap.erase(workerId);
            _allocate_island_work(record.islandId, record.workData);
        }
    }
}

void distributed_controller::set_accept_peer_builds(const bool accept)
{
    _acceptPeerBuilds.store(accept);
}

void distributed_controller::set_rejoin_timeout(const std::chrono::milliseconds timeout)
{
    _rejoinTimeoutMs.store(timeout.count());
}

void distributed_controller::set_population_free_algorithms(std::unordered_set<std::string> names)
{
    std::scoped_lock lock{_populationFreeGuard};
    _populationFree = std::move(names);
}

void distributed_controller::run_server()
{
    _serverThread = std::thread([this]
    {
        for (;;)
        {
            // One bad message is dropped; only the context shutdown in the destructor ends the thread
            try
            {
                // Wakes at least once a second, so that departed workers are checked without a message
                _poller.wait(std::chrono::milliseconds{1000});
                _expire_departed_workers();
            }
            catch (const zmq::error_t& e)
            {
                if (e.num() == ETERM)
                    return;
                dist_logger()->error("Controller dropped a message: {}", e.what());
            }
            catch (const std::exception& e)
            {
                dist_logger()->error("Controller dropped a message: {}", e.what());
            }
            catch (...)
            {
                dist_logger()->error("Controller dropped a message: unknown exception");
            }
        }
    });
}

distributed_controller::~distributed_controller()
{
    if (_serverThread.joinable())
    {
        // Ends the server thread's wait; its sockets are closed after the join, from this thread
        _ctx.shutdown();
        _serverThread.join();
    }

    // Only once the server thread is gone, so that nothing changes while the files are written
    _settings.save();
    _calibration.save();
}

//####################################################################################
//# Other public member functions
//#####################################################################################

worker_info_repository& distributed_controller::get_worker_info_repository()
{
    return _settings().workerInfo;
}

calibration_repository& distributed_controller::get_calibration()
{
    return _calibration();
}
