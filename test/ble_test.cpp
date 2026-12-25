// Tests of the BLE logic that needs no BlueZ.

#include "check.hpp"
#include "logic.hpp"

using namespace esca::ble;
using namespace std::chrono;

TEST("UUIDs normalise to the 128-bit form")
{
    CHECK(normalizeUuid("2A6E") == "00002a6e-0000-1000-8000-00805f9b34fb");
    CHECK(normalizeUuid("0x2a19") == "00002a19-0000-1000-8000-00805f9b34fb");
    CHECK(normalizeUuid("5E7C0001-8A3D-4F3E-9B8C-2D1F0E6A7B10") == "5e7c0001-8a3d-4f3e-9b8c-2d1f0e6a7b10");
    CHECK_THROWS(normalizeUuid("xyz"));
    CHECK_THROWS(normalizeUuid("5e7c0001-8a3d-4f3e-9b8c2d1f0e6a7b10"));
}

TEST("addresses and object paths")
{
    CHECK(devicePath("/org/bluez/hci0", "aa:bb:cc:dd:ee:0f") == "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_0F");
    CHECK(*addrFromPath("/org/bluez/hci0/dev_AA_BB_CC_DD_EE_0F/service000a") == "AA:BB:CC:DD:EE:0F");
    CHECK(!addrFromPath("/org/bluez/hci0"));
    CHECK(deviceOfPath("/org/bluez/hci0/dev_AA_BB_CC_DD_EE_0F/service000a/char000b") == "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_0F");
    CHECK_THROWS(devicePath("/org/bluez/hci0", "AA:BB"));
    CHECK_THROWS(devicePath("/org/bluez/hci0", "AA-BB-CC-DD-EE-FF"));
}

TEST("scan filters")
{
    CHECK(matchesFilter({}, {}));
    CHECK(matchesFilter({ "0000181a-0000-1000-8000-00805f9b34fb" }, { "181A" }));
    CHECK(!matchesFilter({ "0000180f-0000-1000-8000-00805f9b34fb" }, { "181a" }));
    CHECK(!matchesFilter({}, { "181a" }));
}

TEST("back-off doubles to 60 s and resets")
{
    Backoff b;
    const auto t0 = Backoff::Clock::now();
    CHECK(b.due(t0));
    b.failed(t0);
    CHECK(!b.due(t0) && b.due(t0 + seconds(1)) && b.delay() == seconds(2));
    for (int i = 0; i < 10; ++i)
        b.failed(t0);
    CHECK(b.delay() == seconds(60));
    b.succeeded();
    CHECK(b.delay() == seconds(1) && b.due(t0));
}

TEST("set-up lines: split writes, CRLF, oversize dropped")
{
    LineAssembler a(16);
    CHECK(a.feed({ '{', '"', 'a' }).empty());
    auto l = a.feed({ '"', '}', '\r', '\n', '{', '}', '\n' });
    CHECK(l.size() == 2 && l[0] == "{\"a\"}" && l[1] == "{}");
    std::vector<uint8_t> big(40, 'x');
    big.push_back('\n');
    big.push_back('1');
    big.push_back('\n');
    l = a.feed(big);
    CHECK(l.size() == 1 && l[0] == "1");
    const auto chunks = chunkLine(std::string(45, 'y'), 20);
    CHECK(chunks.size() == 3 && chunks[2].size() == 6 && chunks[2].back() == '\n');
    CHECK(passkeyText(4242) == "004242");
}

int main() { return check::run_all(); }
