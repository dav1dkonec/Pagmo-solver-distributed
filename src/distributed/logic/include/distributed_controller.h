#pragma once
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "calibration_repository.h"
#include "controller_settings.h"
#include "logger_control.h"
#include "router_socket.h"
#include "settings.h"
#include "worker_info_repository.h"
#include "zmq.hpp"
#include "zmq_addon.hpp"

/**
 * A helper struct, used to keep track of which worker is allocated which island's work,
 * so we can re-allocate in case the worker disconnects or fails.
 */
struct work_allocation_record
{
    std::string islandId;
    std::vector<std::byte> workData;
    // Generations the unit runs in all, per cycle times the node's cycles, as the controller sent
    // them out. The worker's answer is ignored: this feeds the planner, and a node must not size
    // its own share.
    size_t unitGenerations{};
    // The algorithm sent out; the worker's answer is not trusted to name it
    std::string algoName;
};


class distributed_controller
{
    // Interval between which the socket sends ping messages
    int _heartbeat_interval;
    // Peer is considered dead if no ping is received after this interval
    int _heartbeat_timeout;
    // Maximal SYN packet interval (for when worker is not reachable) exponentially increases to this value
    int _reconnect_ivl_max;

    zmq::context_t _ctx;

    distributed::router_socket _workersSocket;
    distributed::router_socket _islandsSocket;
    // Declared after the sockets it watches: members are destroyed in reverse order,
    // so it is gone before they close
    zmq::active_poller_t _poller;
    std::thread _serverThread;

    // "Settings" such as worker performance metrics, saved and loaded from the filesystem; both are
    // read from two threads, so they are saved only by the server thread, after a change
    settings<controller_settings> _settings;
    // Stopping points by node, solver and problem, in a file next to the settings
    settings<calibration_repository> _calibration;

    // Islands which cannot be allocated to any worker (_freeWorkersPool is empty) are stored here along with their data
    std::unordered_map<std::string, std::vector<std::byte>> _islandsWaitingForAlloc{};
    // Worker nodes ready to be allocated to an island
    std::unordered_set<std::string> _freeWorkersPool{};
    // Pairs of {workerID, work record} indicate which worker is currently being used by which island
    std::unordered_map<std::string, work_allocation_record> _workAllocationMap{};
    // Workers that dropped off while holding a unit, and since when; they keep it while they may rejoin
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> _departedWorkers{};
    // How long a departed worker keeps its unit; atomic because the solver sets it from another thread
    std::atomic<long long> _rejoinTimeoutMs{60'000};
    // Whether builds offered by workers are catalogued; set by the solver from another thread
    std::atomic<bool> _acceptPeerBuilds{true};
    // Algorithms that evolve no population; set by the solver, read when results arrive
    std::unordered_set<std::string> _populationFree{};
    std::mutex _populationFreeGuard{};

    void _expire_departed_workers();

    void _add_free_worker(const std::string& workerId);
    void _handle_Workers_Socket_Msg();
    void _handle_Islands_Socket_Msg();

    void _allocate_island_work(const std::string& islandId, const std::vector<std::byte>& workData);

    void _allocate_worker_to_island(const std::string& islandId, const std::vector<std::byte>& workData);
    std::tuple<std::string, std::vector<std::byte>> _pop_waiting_island();

public:
    explicit distributed_controller(const std::string& controllerAddress,
                                    int heartbeatInterval = 1000,
                                    int heartbeatTimeout = 15000,
                                    int reconnectIvlMax = 1000,
                                    const std::filesystem::path& settingsFilePath = "./controller_settings.xml"
                                    );

    void run_server();

    // A worker that drops off and is not back within this long loses its unit to another node
    void set_rejoin_timeout(std::chrono::milliseconds timeout);

    // Off, only builds placed in the cache by hand are served; an offered build cannot be verified
    void set_accept_peer_builds(bool accept);

    // A unit of these runs one start on one core, so it measures the algorithm, not the node
    void set_population_free_algorithms(std::unordered_set<std::string> names);

    ~distributed_controller();

    worker_info_repository& get_worker_info_repository();

    calibration_repository& get_calibration();
};
