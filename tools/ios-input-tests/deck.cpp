// SPDX-License-Identifier: GPL-3.0-or-later
#include "AZDeckLayout.h"
#include <cassert>
#include <cstdio>
int main() {
    unsigned n = 0;
    for (bool land : {false, true})
        for (int w = land ? 440 : 304; w <= (land ? 1000 : 500); w += 3)
            for (int h = land ? 165 : 108; h <= (land ? 480 : 196); h += 2) {
                const auto deck = AZDeck::Place(w,h,land);
                for (unsigned i=0; i<deck.size(); ++i) {
                    auto a=deck[i];
                    assert(a.w>0 && a.h>0 && a.x>=0 && a.y>=0 && a.x+a.w<=w && a.y+a.h<=h);
                    for (unsigned j=0; j<i; ++j) {
                        auto b=deck[j];
                        if (a.x+a.w>b.x+.01 && a.y+a.h>b.y+.01 &&
                            b.x+b.w>a.x+.01 && b.y+b.h>a.y+.01) {
                            std::fprintf(stderr, "Overlap %d x %d buttons %u and %u\n",w,h,i,j);
                            return 1;
                        }
                    }
                }
                ++n;
            }
    std::printf("Passed %u controller layouts including compact widths and rotations\n", n);
}
