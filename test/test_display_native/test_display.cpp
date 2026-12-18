#include <unity.h>
#include <random>
#include "../../src/display_logic.h"

using namespace lcd;
void setUp() {}
void tearDown() {}

static void clipping_and_pairs() {
    Frame a{};
    a.put(-1,1,7);
    a.put(W,0,6);
    a.put(0,H,2);
    a.put(0,-1,2);
    TEST_ASSERT_EQUAL(0,a.get(0,1));
    TEST_ASSERT_EQUAL(0,a.get(W-1,0));
    a.put(0,0,5);
    a.put(1,0,8);
    TEST_ASSERT_EQUAL(5,a.get(0,0));
    TEST_ASSERT_EQUAL(8,a.get(1,0));
    a.put(0,0,2);
    TEST_ASSERT_EQUAL(8,a.get(1,0));
}

static void full_then_idle() {
    Frame a{};
    for (int y=0; y<H; y+=Rows) {
        TEST_ASSERT_EQUAL(W,a.dirty(nullptr,y).width);
        TEST_ASSERT_EQUAL(0,a.dirty(&a,y).width);
    }
}

static void erase_last_pixel() {
    Frame a{}, old{};
    old.put(W-1,H-1,4);
    Band b = a.dirty(&old,H-Rows);
    TEST_ASSERT_EQUAL(W-2,b.x);
    TEST_ASSERT_EQUAL(2,b.width);
    TEST_ASSERT_EQUAL(0,a.dirty(&old,H-2*Rows).width);
    uint16_t stripe[Rows*2+1];
    stripe[Rows*2] = 99;
    a.expand(b,H-Rows,stripe);
    TEST_ASSERT_EQUAL(0,stripe[Rows*2-1]);
    TEST_ASSERT_EQUAL(99,stripe[Rows*2]);
}

static void reconstruct_panel() {
    Frame a{}, old{};
    uint16_t screen[H][W] = {}, stripe[W*Rows];
    std::mt19937 gen(317);
    for (int n=0; n<1000; ++n) {
        if (n%11==0) a.clear();
        for (int j=0; j<n%64; ++j) {
            const int x=gen()%W, y=gen()%H;
            a.put(x,y,gen()%9);
        }
        for (int y=0; y<H; y+=Rows) {
            Band b=a.dirty(n ? &old : nullptr,y);
            TEST_ASSERT_TRUE(b.x>=0 && b.width>=0 && b.x+b.width<=W);
            if (!b.width) continue;
            a.expand(b,y,stripe);
            for (int i=0; i<Rows; ++i)
                memcpy(&screen[y+i][b.x],stripe+i*b.width,b.width*sizeof(uint16_t));
        }
        for (int y=0; y<H; ++y)
            for (int x=0; x<W; ++x)
                if (screen[y][x]!=palette[a.get(x,y)]) TEST_FAIL_MESSAGE("stale panel pixel");
        old=a;
    }
}
int main() {
    UNITY_BEGIN();
    RUN_TEST(clipping_and_pairs);
    RUN_TEST(full_then_idle);
    RUN_TEST(erase_last_pixel);
    RUN_TEST(reconstruct_panel);
    return UNITY_END();
}
