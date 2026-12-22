/* SPDX-License-Identifier: MIT */
/* test_handlers.m - every handler of a command buffer runs once, in order, and is released. */
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rv_handlers.h"

static int gLive;
@interface Token : NSObject
@end
@implementation Token
- (instancetype)init {
    self = [super init];
    ++gLive;
    return self;
}
- (void)dealloc {
    --gLive;
    [super dealloc];
}
@end

static void invoke(id block, id arg) {
    ((void (^)(id))block)(arg);
}
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            printf("FAIL line %d: %s\n", __LINE__, #x);                                                      \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

int main(void) {
    @autoreleasepool {
        static int order[100], ran;
        struct rv_handlers h = {0};
        rv_handlers_run(rv_handlers_take(&h), nil, invoke); /* an empty list */
        for (int round = 0; round < 2; ++round) {
            ran = 0;
            for (int i = 0; i < 100; ++i) {
                Token *t = [[Token alloc] init];
                rv_handlers_add(&h, ^(id cb) {
                  (void)cb;
                  (void)t;
                  order[ran++] = i;
                });
                [t release];
            }
            CHECK(gLive == 100);
            const struct rv_handlers taken = rv_handlers_take(&h);
            CHECK(!h.n && !h.list && taken.n == 100);
            if (round) { /* a command buffer that is never committed */
                rv_handlers_free(taken);
                CHECK(ran == 0);
            } else {
                rv_handlers_run(taken, nil, invoke);
                CHECK(ran == 100);
                for (int i = 0; i < 100; ++i)
                    CHECK(order[i] == i);
            }
            CHECK(gLive == 0);
        }
    }
    puts("handlers: 100 run in order and are released");
    return 0;
}
