// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <algorithm>

namespace AZDeck {
struct Box { double x{}, y{}, w{}, h{}; };
using Layout = std::array<Box, 15>;
// Up, Down, Left, Right, A, B, X, Y, L, R, ZL, ZR, Start, Select, Stick.
// All visual and hit boxes share one geometry. The center is free for touch input.
inline Layout Place(double w, double h, bool wide, double touchX = 0, double touchY = 0) {
    Layout out{};
    if (w < 1 || h < 1) return out;
    auto put = [&](int i, double x, double y, double dx, double dy) {
        out[i] = {x - dx/2, y - dy/2, dx, dy};
    };
    const double edge = std::min(w * .225, wide ? 80. : 76.);
    const bool corner = wide && touchX >= edge*3.2 && touchX < w;
    const double right = w - edge;
    const double cap = std::min(wide ? 32. : 30., h * .145);
    const double pair = wide ? edge : w/4;
    const double trigger = std::min(80., pair * .89);
    put(8,  pair*.5, cap*.58, trigger, cap);
    put(10, pair*1.5,cap*.58, trigger, cap);
    const double limit = corner && touchY < cap*1.1+3 ? touchX - 3 : w;
    put(11,limit-pair*1.5,cap*.58,trigger,cap);
    put(9, limit-pair*.5,cap*.58,trigger,cap);
    const double stick = std::min({wide ? 74. : 62., h*.31, edge*1.2});
    put(14, edge, cap*1.22 + stick*.5, stick, stick);
    const double menu = std::min(30., h*.135);
    const double width = std::min(64., w*.146);
    const double menuY = h - menu*.65;
    const double low = wide ? menuY - menu*.65 : h*.986;
    const double high = cap*1.24 + stick;
    const double d = std::min({wide ? 36. : 30., (low-high)/3.1, edge*.59});
    const double cy = (high+low)/2;
    put(0,edge,cy-d,d,d); put(1,edge,cy+d,d,d);
    put(2,edge-d,cy,d,d); put(3,edge+d,cy,d,d);
    // If the lower screen grows too tall, slide the face cluster to its
    // left instead of shrinking the controls below a usable size.
    const bool shift = corner && touchY - cap*1.22 < 110;
    const double faceLow = corner && !shift ? std::min(low, touchY-3.) : low;
    const double corridor = shift ? (touchX-edge*1.59-8.)/3.15 : edge;
    const double f = std::min({wide ? 48. : 44., edge*.59, (faceLow-cap*1.22)/3.25, corridor});
    const double faceRight = shift ? touchX - 1.545*f - 4. : right;
    const double pitch = f*1.045;
    const double fy = wide ? std::min((faceLow+cap*1.22)/2, cap*1.22+pitch*1.65) : (faceLow+cap*1.22)/2;
    put(4,faceRight+pitch,fy,f,f); put(5,faceRight,fy+pitch,f,f);
    put(6,faceRight,fy-pitch,f,f); put(7,faceRight-pitch,fy,f,f);
    if (wide) {
        put(12,edge + width*.55,menuY,width,menu);
        put(13,edge - width*.55,menuY,width,menu);
    } else {
        put(12,w/2+width*.54,menuY,width,menu);
        put(13,w/2-width*.54,menuY,width,menu);
    }
    return out;
}
}
