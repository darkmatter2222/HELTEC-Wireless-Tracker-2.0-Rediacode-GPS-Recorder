#include <unity.h>
#include <algorithm>
#include <random>
#include <string>
#include <vector>
#include <cstdlib>
#include <cstdio>
#include "../../src/delivery.h"
#include "../../src/button_logic.h"
#include "../../src/dose_gate.h"

using delivery::Result;
void setUp() {}
void tearDown() {}

struct FakeLink {
    std::string source, received;
    size_t ack = 0, calls = 0, readLimit = 8192;
    std::vector<size_t> ends;
    Result run(size_t failAt = 0, size_t cut = SIZE_MAX) {
        uint8_t buffer[8192];
        size_t cursor = ack;
        auto read = [&](uint8_t* dst, size_t want) -> size_t {
            if (cursor >= cut) return 0;
            size_t n = std::min({want, readLimit, cut - cursor, source.size() - cursor});
            memcpy(dst, source.data() + cursor, n);
            cursor += n;
            return n;
        };
        auto post = [&](uint8_t* data, size_t n, size_t offset) {
            ++calls;
            if (calls == failAt) return false;
            if (offset != received.size() || !n || n > sizeof(buffer) ||
                data[n-1] != '\n' || memcmp(data, source.data() + offset, n)) return false;
            received.append((char*)data, n);
            ends.push_back(received.size());
            return true;
        };
        return delivery::transfer(buffer, sizeof(buffer), source.size(), ack, read, post);
    }
};

void exact_boundary() {
    for (size_t i = 1; i <= 8; ++i) {
        FakeLink link;
        link.source = std::string(i * 8192, '\n');
        TEST_ASSERT_TRUE(link.run() == Result::Complete);
        TEST_ASSERT_EQUAL(i, link.calls);
        TEST_ASSERT_TRUE(link.received == link.source);
    }
}

void all_tail_sizes() {
    for (size_t boundary : {8192u, 16384u}) {
        for (size_t tail = 0; tail <= 160; ++tail) {
            FakeLink link;
            link.source = std::string(boundary-tail, '\n') + std::string(160, 'r') + "\n";
            TEST_ASSERT_TRUE(link.run() == Result::Complete);
            TEST_ASSERT_TRUE(link.received == link.source);
        }
    }
}

void failed_read() {
    FakeLink link;
    link.source.assign(18000, '\n');
    TEST_ASSERT_TRUE(link.run(0, 9000) == Result::ReadError);
    TEST_ASSERT_EQUAL(8192, link.ack);
    TEST_ASSERT_TRUE(link.run() == Result::Complete);
    TEST_ASSERT_TRUE(link.source == link.received);
}

void malformed_input() {
    FakeLink link;
    TEST_ASSERT_TRUE(link.run() == Result::ReadError);
    link.source = "a\nb";
    TEST_ASSERT_TRUE(link.run() == Result::InvalidRow);
    link.source = std::string(8192, 'x') + "\n";
    TEST_ASSERT_TRUE(link.run() == Result::InvalidRow);
    TEST_ASSERT_EQUAL(0, link.calls);
}

void lost_ack_at_every_chunk() {
    for (size_t fail = 1; fail <= 42; ++fail) {
        FakeLink link;
        for (int i = 0; i < 3600; ++i) link.source += std::string(94, 'a'+i%26) + "\n";
        TEST_ASSERT_TRUE(link.run(fail) == Result::Unconfirmed);
        TEST_ASSERT_EQUAL(link.received.size(), link.ack);
        TEST_ASSERT_TRUE(link.run() == Result::Complete);
        TEST_ASSERT_TRUE(link.source == link.received);
    }
}

void receipt_rules() {
    std::string a(64, 'a'), b(64,'b');
    TEST_ASSERT_TRUE(delivery::verified(200,a.c_str(),a.c_str()));
    for (int status : {-1,0,201,204,301,401,413,429,500,503})
        TEST_ASSERT_FALSE(delivery::verified(status,a.c_str(),a.c_str()));
    TEST_ASSERT_FALSE(delivery::verified(200,a.c_str(),b.c_str()));
    TEST_ASSERT_FALSE(delivery::verified(200,a.c_str(),""));
    TEST_ASSERT_FALSE(delivery::verified(200,"",""));
}

void outage_and_time_wrap() {
    TEST_ASSERT_EQUAL(60000, delivery::retryDelay(60000,0,false));
    TEST_ASSERT_EQUAL(15000, delivery::retryDelay(60000,1,false));
    TEST_ASSERT_EQUAL(30000, delivery::retryDelay(60000,2,false));
    for (int n = 3; n < 10000; ++n) {
        TEST_ASSERT_EQUAL(60000, delivery::retryDelay(60000,n,false));
        TEST_ASSERT_EQUAL(15000, delivery::retryDelay(60000,n,true));
    }
    TEST_ASSERT_FALSE(delivery::due(UINT32_MAX - 5, 10));
    TEST_ASSERT_TRUE(delivery::due(10, 10));
    TEST_ASSERT_TRUE(delivery::due(1,UINT32_MAX));
}

void random_disconnects() {
    std::mt19937 rng(0x5eeda11u);
    const char* env = getenv("TRACKER_TRIALS");
    int trials = env ? atoi(env) : 4096;
    TEST_ASSERT_GREATER_OR_EQUAL(1,trials);
    for (int t = 0; t < trials; ++t) {
        FakeLink link;
        link.readLimit = 1 + rng()%4096;
        const size_t rows = 1 + rng()%1600;
        for (size_t r=0; r < rows; ++r)
            link.source += std::string(1 + rng()%158, 'a'+rng()%26) + "\n";
        // Count real row-aligned POSTs independently. An aligned 8192-byte
        // file has no second POST at which to inject a disconnect.
        size_t blocks = 0;
        for (size_t pos = 0; pos < link.source.size(); ++blocks)
            pos = link.source.rfind('\n', pos + 8191) + 1;
        const size_t fail = 1 + rng()%blocks;
        TEST_ASSERT_TRUE(link.run(fail) == Result::Unconfirmed);
        TEST_ASSERT_TRUE(link.run() == Result::Complete);
        TEST_ASSERT_TRUE(link.source == link.received);
    }
}

void input_under_load() {
    std::mt19937 rng(13);
    blogic::State state;
    uint32_t now = UINT32_MAX - 2000;
    for (int n=0; n<10000; ++n) {
        const bool hold = n%7 == 0;
        const int duration = hold ? 900 : 80 + rng()%221;
        int shortCount=0, longCount=0;
        for (int t=0; t<duration+100; t+=5, now+=5) {
            auto event=blogic::poll(now, t>=duration, state, 30, 800);
            shortCount += event == blogic::Short;
            longCount += event == blogic::Long;
        }
        TEST_ASSERT_EQUAL(hold ? 0 : 1,shortCount);
        TEST_ASSERT_EQUAL(hold ? 1 : 0,longCount);
    }
}

void picker_and_checkpoint() {
    for (int i=0; i<=24; ++i) {
        int start=blogic::pickerStart(i,5);
        TEST_ASSERT_TRUE(i>=start && i<start+5);
    }
    uint32_t saved = 0;
    int writes=0;
    for (uint32_t now=30000; now<=900000; now+=30000) {
        if (shouldSaveDose(0.001f,0.f,now-saved,0.5f,300000)) {
            saved = now;
            ++writes;
        }
    }
    TEST_ASSERT_EQUAL(3,writes);
}

void emit_fixture() {
    FakeLink link;
    link.source = "timestampMs,uSvPerHour,cps,latitude,longitude,deviceId,speedKph,bearingDeg,altitudeM,hdop,event,accuracyM\r\n";
    for (int i=0;i<3600;++i)
        link.source += std::to_string(1700000000000ULL+i*1000ULL) +
            ",0.125000,7.300,34.0000000,-84.0000000,001122334455,12.00,0.0,222.0,1.00,,5.00\n";
    TEST_ASSERT_TRUE(link.run(19) == Result::Unconfirmed);
    TEST_ASSERT_TRUE(link.run() == Result::Complete);
    TEST_ASSERT_TRUE(link.source == link.received);
    const char* path = getenv("TRACKER_FIXTURE");
    if (!path) return;
    auto f = fopen(path,"wb");
    TEST_ASSERT_NOT_NULL(f);
    size_t pos = 0;
    for (auto end: link.ends) {
        TEST_ASSERT_EQUAL(end-pos, fwrite(link.received.data()+pos,1,end-pos,f));
        fputc(0,f);
        pos=end;
    }
    TEST_ASSERT_EQUAL(0, fclose(f));
}

void durable_cursor() {
    size_t value = 19;
    for (auto invalid : {"", "-1", " 1", "2a", "999", "1000", "18446744073709551616000"}) {
        TEST_ASSERT_FALSE(delivery::cursor(invalid,999,value));
        TEST_ASSERT_EQUAL(19,value);
    }
    TEST_ASSERT_TRUE(delivery::cursor("998",999,value));
    TEST_ASSERT_EQUAL(998,value);
    TEST_ASSERT_TRUE(delivery::cursor("0",999,value));
    TEST_ASSERT_EQUAL(0,value);
}

void final_receipt() {
    std::string a(64,'a'), b(64,'b');
    auto ok = [&](int code, const char* protocol, bool final, const char* receipt) {
        return delivery::fileReceipt(code,protocol,a.c_str(),a.c_str(),final,b.c_str(),receipt);
    };
    TEST_ASSERT_TRUE(ok(200,"file-v1",false,""));
    TEST_ASSERT_FALSE(ok(200,"file-v1",true,""));
    TEST_ASSERT_FALSE(ok(200,"file-v1",true,a.c_str()));
    TEST_ASSERT_FALSE(ok(200,"",true,b.c_str()));
    TEST_ASSERT_FALSE(ok(503,"file-v1",true,b.c_str()));
    TEST_ASSERT_TRUE(ok(200,"file-v1",true,b.c_str()));
}

void lan_capacity() {
    TEST_ASSERT_EQUAL(8192,delivery::capacity(false,150000,100000));
    TEST_ASSERT_EQUAL(8192,delivery::capacity(true,98303,100000));
    TEST_ASSERT_EQUAL(8192,delivery::capacity(true,98304,49151));
    TEST_ASSERT_EQUAL(16384,delivery::capacity(true,98304,49152));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(durable_cursor);
    RUN_TEST(final_receipt);
    RUN_TEST(lan_capacity);
    RUN_TEST(exact_boundary);
    RUN_TEST(all_tail_sizes);
    RUN_TEST(failed_read);
    RUN_TEST(malformed_input);
    RUN_TEST(lost_ack_at_every_chunk);
    RUN_TEST(receipt_rules);
    RUN_TEST(outage_and_time_wrap);
    RUN_TEST(random_disconnects);
    RUN_TEST(input_under_load);
    RUN_TEST(picker_and_checkpoint);
    RUN_TEST(emit_fixture);
    return UNITY_END();
}
