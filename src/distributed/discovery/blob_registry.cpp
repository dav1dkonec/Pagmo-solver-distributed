#include "blob_registry.h"

#include <cstdio>

#include "logger_init.h"

#if defined(WIN32)
// Exported by the worker's executable; a DLL finds it there, see _shared_instance()
extern "C" __declspec(dllexport) blob_registry* distributed_blob_registry()
{
    static blob_registry instance;
    return &instance;
}

blob_registry& blob_registry::_shared_instance()
{
    static blob_registry* const instance = []
    {
        const auto shared = reinterpret_cast<blob_registry* (*)()>(
            GetProcAddress(GetModuleHandleW(nullptr), "distributed_blob_registry"));
        return shared ? shared() : distributed_blob_registry();
    }();
    return *instance;
}
#endif

std::optional<std::vector<std::byte>> blob_registry::lookup(const std::string& key) const
{
    std::lock_guard<std::mutex> lock{_mutex};

    const auto found = _blobs.find(key);
    return (found != _blobs.end()) ? std::optional{found->second} : std::nullopt;
}

void blob_registry::put(const std::string& key, std::vector<std::byte> data)
{
    std::lock_guard<std::mutex> lock{_mutex};
    _blobs.insert_or_assign(key, std::move(data));
}

void blob_registry::register_provider(const blob_provider& providerFunc)
{
    std::lock_guard<std::mutex> lock{_mutex};
    _provider = providerFunc;
}

std::optional<std::vector<std::byte>> blob_registry::fetch(const std::string& key)
{
    // Held across the provider call, as in udp_registry: its socket identity serves one request.
    std::lock_guard<std::mutex> lock{_mutex};

    if (const auto found = _blobs.find(key); found != _blobs.end())
    {
        return found->second;
    }

    if (_fetched.contains(key))
    {
        return _fetched.get(key);
    }

    if (!_provider)
    {
        dist_logger()->error("Blob {} is not held locally and no provider is registered", key);
        return std::nullopt;
    }

    auto fetched = _provider(key);
    if (!fetched)
    {
        dist_logger()->error("The controller did not provide blob {}", key);
        return std::nullopt;
    }

    // The key is derived from the content, so a corrupted or swapped blob does not match it
    if (make_key(*fetched) != key)
    {
        dist_logger()->error("Blob {} from the controller does not match its key", key);
        return std::nullopt;
    }

    dist_logger()->debug("Fetched blob {} from the controller, {} B", key, fetched->size());

    _fetched.put(key, *fetched);

    return fetched;
}

std::string blob_registry::make_key(const std::vector<std::byte>& data)
{
    // FNV-1a; distinguishes data sets within a run, not an attacker's chosen collisions.
    uint64_t hash = 1469598103934665603ull;
    for (const std::byte b : data)
    {
        hash ^= static_cast<uint64_t>(b);
        hash *= 1099511628211ull;
    }

    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "blob_%016llx_%zu",
                  static_cast<unsigned long long>(hash), data.size());

    return buffer;
}
