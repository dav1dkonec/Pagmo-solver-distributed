#include <catch2/catch_test_macros.hpp>
#include "blob_registry.h"
#include "defines.h"
#include "sha256.h"
#include "udp_registry.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <system_error>

namespace
{
    std::vector<std::byte> read_file(const std::filesystem::path& path)
    {
        std::ifstream stream{path, std::ios::binary};
        const std::vector<char> chars{std::istreambuf_iterator<char>{stream}, {}};
        const auto bytes = reinterpret_cast<const std::byte*>(chars.data());
        return {bytes, bytes + chars.size()};
    }

    std::vector<std::byte> bytes_of(const std::string& text)
    {
        const auto bytes = reinterpret_cast<const std::byte*>(text.data());
        return {bytes, bytes + text.size()};
    }

    // A platform other than ours, so the registry treats its entries as a peer's builds
    std::string foreign_tag()
    {
        return platform_tag() == "linux-arm64" ? "windows-x86_64" : "linux-arm64";
    }

    // Removes the directory even when a library loaded from it is still mapped (Windows)
    void remove_dir(const std::filesystem::path& dir)
    {
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }
}

TEST_CASE("Peer input - library names and platform tags", "[security]")
{
    SECTION("plain names pass, anything that could form a path does not")
    {
        REQUIRE(is_valid_lib_name("tchain_udp"));
        REQUIRE(is_valid_lib_name("schwefel-udp2"));

        for (const std::string name : {"", "..", "../x", "a/b", "a\\b", "a.b", "a b", "a:b"})
        {
            INFO(name);
            REQUIRE_FALSE(is_valid_lib_name(name));
        }
        REQUIRE(is_valid_lib_name(std::string(128, 'a')));
        REQUIRE_FALSE(is_valid_lib_name(std::string(129, 'a')));
    }

    SECTION("only exact tags of a known OS and architecture have an extension")
    {
        REQUIRE(dll_extension_for_tag("linux-arm64") == ".so");
        REQUIRE(dll_extension_for_tag("darwin-x86_64") == ".dylib");
        REQUIRE(dll_extension_for_tag("windows-x86") == ".dll");
        REQUIRE(dll_extension_for_tag(platform_tag()) == portable_dll_extension());

        for (const std::string tag : {"", "linux", "linux-", "-arm64", "bsd-arm64", "linux-../../x",
                                      "linux-arm64/..", "linux-arm64 ", "windows-x86_64/../../x"})
        {
            INFO(tag);
            REQUIRE(dll_extension_for_tag(tag).empty());
        }
    }
}

TEST_CASE("Peer input - registry refuses names and tags that would form paths", "[security]")
{
    const std::filesystem::path cache = std::filesystem::absolute("./test_peer_paths_cache");
    remove_dir(cache);
    std::filesystem::create_directories(cache);
    udp_registry::get().set_local_cache_dir(cache);
    const auto content = bytes_of("not a library");

    REQUIRE_THROWS(udp_registry::get().initialize_udp("../evil", {}));
    REQUIRE_THROWS(udp_registry::get().construct_udp("../evil"));
    REQUIRE_FALSE(udp_registry::get().get_lib_as_file("../evil").has_value());
    REQUIRE_FALSE(udp_registry::get().get_lib_as_file("peer_lib", "linux-../../x").has_value());

    REQUIRE_FALSE(udp_registry::get().store_lib_for_platform("../evil", foreign_tag(), content));
    REQUIRE_FALSE(udp_registry::get().store_lib_for_platform("peer_lib", "linux-../../x", content));
    REQUIRE_FALSE(udp_registry::get().store_lib_for_platform("peer_lib", platform_tag(), content));

    // Nothing was written next to the cache either
    REQUIRE(std::filesystem::is_empty(cache));
    REQUIRE_FALSE(std::filesystem::exists(cache.parent_path() / "evil"));

    const auto entry = cache / foreign_tag() / ("peer_lib" + dll_extension_for_tag(foreign_tag()));

    SECTION("without a build of our own nothing is catalogued")
    {
        REQUIRE_FALSE(udp_registry::get().store_lib_for_platform("peer_lib", foreign_tag(), content));
        REQUIRE_FALSE(std::filesystem::exists(entry));
    }

    // Our own build, which catalogue entries are tied to
    std::ofstream{cache / ("peer_lib" + portable_dll_extension()), std::ios::binary} << "own build";

    SECTION("a valid peer build is catalogued once and never replaced")
    {
        REQUIRE(udp_registry::get().store_lib_for_platform("peer_lib", foreign_tag(), content));
        REQUIRE(std::filesystem::exists(entry));
        REQUIRE(udp_registry::get().get_lib_file_hashes("peer_lib").contains(foreign_tag()));

        REQUIRE_FALSE(udp_registry::get().store_lib_for_platform("peer_lib", foreign_tag(), bytes_of("other")));
        REQUIRE(read_file(entry) == content);
    }

    SECTION("an entry stored against another build of ours is dropped, and can be supplied again")
    {
        REQUIRE(udp_registry::get().store_lib_for_platform("peer_lib", foreign_tag(), content));
        std::ofstream{entry.string() + ".base", std::ios::trunc} << "an earlier build";

        REQUIRE_FALSE(udp_registry::get().get_lib_file_hashes("peer_lib").contains(foreign_tag()));
        REQUIRE_FALSE(std::filesystem::exists(entry));

        REQUIRE(udp_registry::get().store_lib_for_platform("peer_lib", foreign_tag(), bytes_of("rebuilt")));
        REQUIRE(udp_registry::get().get_lib_file_hashes("peer_lib").contains(foreign_tag()));
        REQUIRE(read_file(entry) == bytes_of("rebuilt"));
    }

    SECTION("an entry without a recorded build of ours is dropped")
    {
        std::filesystem::create_directories(entry.parent_path());
        std::ofstream{entry, std::ios::binary} << "catalogued before entries were tied to a build";

        REQUIRE_FALSE(udp_registry::get().get_lib_file_hashes("peer_lib").contains(foreign_tag()));
        REQUIRE_FALSE(std::filesystem::exists(entry));
    }

    remove_dir(cache);
}

TEST_CASE("Peer input - a fetched library must match the hash its peer announced", "[security]")
{
    // A library that loads, so that only the hash check stands between it and being installed
    const auto library = read_file(LOADABLE_TEST_LIB);
    REQUIRE_FALSE(library.empty());
    const std::string hash = SHA256{}(library.data(), library.size());

    const std::filesystem::path cache = std::filesystem::absolute("./test_peer_hash_cache");
    remove_dir(cache);
    std::filesystem::create_directories(cache);
    udp_registry::get().set_local_cache_dir(cache);

    size_t fetches = 0;
    udp_registry::get().register_udp_provider([&](const std::string&)
    {
        ++fetches;
        return std::optional{library};
    });

    SECTION("a mismatch is neither written nor loaded, and not fetched again")
    {
        const std::map<std::string, std::string> announced{{platform_tag(), std::string(64, '0')}};

        REQUIRE_THROWS(udp_registry::get().initialize_udp("hash_mismatch_lib", announced));
        REQUIRE(fetches == 1);
        REQUIRE(std::filesystem::is_empty(cache));

        REQUIRE_THROWS(udp_registry::get().initialize_udp("hash_mismatch_lib", announced));
        REQUIRE(fetches == 1);
    }

    SECTION("a match is installed")
    {
        REQUIRE_NOTHROW(udp_registry::get().initialize_udp("hash_match_lib", {{platform_tag(), hash}}));
        REQUIRE(fetches == 1);
        REQUIRE(std::filesystem::exists(cache / ("hash_match_lib" + portable_dll_extension())));
    }

    udp_registry::get().register_udp_provider({});
    remove_dir(cache);
}

TEST_CASE("Peer input - fetched blobs are checked against their key and bounded", "[security]")
{
    auto& registry = blob_registry::get();

    std::map<std::string, std::vector<std::byte>> served;
    size_t fetches = 0;
    registry.register_provider([&](const std::string& key) -> std::optional<std::vector<std::byte>>
    {
        ++fetches;
        const auto found = served.find(key);
        return found != served.end() ? std::optional{found->second} : std::nullopt;
    });

    const auto blob = [&](const std::string& text)
    {
        const auto data = bytes_of(text);
        const auto key = blob_registry::make_key(data);
        served[key] = data;
        return key;
    };

    SECTION("a blob that does not match its key is refused")
    {
        const auto key = blob_registry::make_key(bytes_of("peer input blob, expected"));
        served[key] = bytes_of("peer input blob, swapped");

        REQUIRE_FALSE(registry.fetch(key).has_value());
    }

    SECTION("only the last two fetched blobs are kept")
    {
        const auto first = blob("peer input blob 1");
        const auto second = blob("peer input blob 2");
        const auto third = blob("peer input blob 3");

        REQUIRE(registry.fetch(first).has_value());
        REQUIRE(registry.fetch(second).has_value());
        REQUIRE(registry.fetch(third).has_value());
        REQUIRE(fetches == 3);

        REQUIRE(registry.fetch(third).has_value());
        REQUIRE(fetches == 3);

        REQUIRE(registry.fetch(first).has_value());
        REQUIRE(fetches == 4);
    }

    SECTION("blobs put by the controller are kept regardless")
    {
        const auto own = bytes_of("peer input blob, the controller's own");
        const auto key = blob_registry::make_key(own);
        registry.put(key, own);

        for (const auto* text : {"peer input blob 4", "peer input blob 5", "peer input blob 6"})
        {
            REQUIRE(registry.fetch(blob(text)).has_value());
        }

        REQUIRE(registry.lookup(key) == own);
    }

    registry.register_provider({});
}
