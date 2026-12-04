#pragma once
#include "vision/ContourTypes.hpp"
#include "AsheAmmoTemplates.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <span>
#include <vector>

// Shared segmentation and observed HUD digit glyphs. Extracted unchanged from
// the validated Ashe detector; hero-specific anchors remain separate.
namespace V2::Vision::HudAmmoDetail {
struct Piece { int left, top, right, bottom, pixels; };
inline int Width(const Piece& p) { return p.right-p.left; }
inline int Height(const Piece& p) { return p.bottom-p.top; }

struct HudMask {
    int left=0, top=0, width=0, height=0;
    std::vector<std::uint8_t> pixels;
    bool At(int x,int y) const {
        return x>=left && y>=top && x<left+width && y<top+height &&
            pixels[static_cast<size_t>(y-top)*width+x-left]!=0;
    }
};

inline std::array<std::uint64_t,24> Normalize(const HudMask& mask,const Piece& p,int width) {
    std::array<std::uint64_t,24> rows{};
    for(int y=0;y<24;++y)for(int x=0;x<width;++x) {
        const int sx=p.left+(2*x+1)*Width(p)/(2*width);
        const int sy=p.top+(2*y+1)*Height(p)/48;
        if(mask.At(sx,sy))rows[y]|=std::uint64_t{1}<<x;
    }
    return rows;
}

inline double Match(const std::array<std::uint64_t,24>& rows,const Piece& p,
    const AsheAmmoDetail::GlyphTemplate& model) {
    const double aspect=double(Width(p))/Height(p);
    if(std::abs(aspect/model.aspect-1.0)>0.28)return 0.0;
    int intersection=0,united=0;
    for(size_t y=0;y<rows.size();++y) {
        intersection+=std::popcount(rows[y]&model.rows[y]);
        united+=std::popcount(rows[y]|model.rows[y]);
    }
    return united ? double(intersection)/united : 0.0;
}

struct Digit { int value=-1; double confidence=0.0; };
inline Digit Recognize(const HudMask& mask,const Piece& p,
    std::span<const AsheAmmoDetail::GlyphTemplate> extraTemplates = {}) {
    const auto rows=Normalize(mask,p,16);
    std::array<double,10> scores{};
    for(const auto& model:AsheAmmoDetail::kTemplates)
        if(model.digit>=0)scores[model.digit]=(std::max)(scores[model.digit],Match(rows,p,model));
    for(const auto& model:extraTemplates)
        if(model.digit>=0)scores[model.digit]=(std::max)(scores[model.digit],Match(rows,p,model));
    int best=0;
    for(int i=1;i<10;++i)if(scores[i]>scores[best])best=i;
    double second=0;
    for(int i=0;i<10;++i)if(i!=best)second=(std::max)(second,scores[i]);
    // An unobserved glyph, clipped glyph, or competing interpretation is unknown.
    if(scores[best]<0.80 || scores[best]-second<0.13)return {};
    return {best,scores[best]};
}

struct Candidate { size_t index; Digit digit; };

inline bool SegmentHud(const Frame& frame, HudMask& mask, std::vector<Piece>& pieces) {
    pieces.clear();
    if(frame.width<640 || frame.height<360 || frame.width>8192 || frame.height>8192 ||
        static_cast<size_t>(frame.width)*frame.height>33554432 ||
        frame.pixels.size()!=static_cast<size_t>(frame.width)*frame.height*4)return false;
    // Search a broad lower-right region; do not assume the image's dimensions
    // equal the game viewport (window borders and taskbars may be captured).
    mask.left=frame.width*7/10;mask.top=frame.height*7/10;
    mask.width=frame.width-mask.left;mask.height=frame.height-mask.top;
    const size_t maskArea = static_cast<size_t>(mask.width)*mask.height;
    mask.pixels.resize(maskArea);

    thread_local std::vector<std::uint8_t> tlRowHasPixel;
    thread_local std::vector<std::uint8_t> tlUnvisited;
    struct HudCell { int x; int y; };
    thread_local std::vector<HudCell> tlPending;

    tlRowHasPixel.resize(static_cast<size_t>(mask.height));
    tlUnvisited.resize(maskArea);
    bool anyPixel = false;
    for(int y=0;y<mask.height;++y) {
        const std::uint8_t* rowPix = frame.pixels.data() +
            (static_cast<size_t>(y+mask.top)*frame.width + mask.left)*4;
        std::uint8_t* dstMask = mask.pixels.data() + static_cast<size_t>(y)*mask.width;
        std::uint8_t* dstUnv = tlUnvisited.data() + static_cast<size_t>(y)*mask.width;
        bool rowAny = false;
        for(int x=0;x<mask.width;++x) {
            const auto b=rowPix[x*4], g=rowPix[x*4+1], r=rowPix[x*4+2];
            const int low=(std::min)({b,g,r}), high=(std::max)({b,g,r});
            const std::uint8_t hit = (low>170 && high-low<45) ? 1u : 0u;
            dstMask[x] = hit;
            dstUnv[x] = hit;
            if (hit) rowAny = true;
        }
        tlRowHasPixel[static_cast<size_t>(y)] = rowAny ? 1u : 0u;
        if (rowAny) anyPixel = true;
    }
    if (!anyPixel) return true;

    if (tlPending.capacity() < 2048) tlPending.reserve(2048);
    if (pieces.capacity() < 64) pieces.reserve(64);
    const int w = mask.width;
    const int h = mask.height;
    const int wMinus1 = w - 1;
    const int hMinus1 = h - 1;
    for(int y=0;y<h;++y) {
        if (!tlRowHasPixel[static_cast<size_t>(y)]) continue;
        const size_t rowBase = static_cast<size_t>(y)*w;
        for(int x=0;x<w;++x) {
            const size_t at = rowBase + x;
            if(!tlUnvisited[at])continue;
            tlPending.clear();tlPending.push_back(HudCell{x,y});tlUnvisited[at]=0;
            Piece piece{x,y,x+1,y+1,0};
            for(size_t next=0;next<tlPending.size();++next) {
                const int cx=tlPending[next].x, cy=tlPending[next].y;
                if (cx < piece.left) piece.left = cx;
                if (cy < piece.top) piece.top = cy;
                if (cx + 1 > piece.right) piece.right = cx + 1;
                if (cy + 1 > piece.bottom) piece.bottom = cy + 1;
                ++piece.pixels;
                const int nyMin = cy > 0 ? cy - 1 : 0;
                const int nyMax = cy < hMinus1 ? cy + 1 : hMinus1;
                const int nxMin = cx > 0 ? cx - 1 : 0;
                const int nxMax = cx < wMinus1 ? cx + 1 : wMinus1;
                for(int ny=nyMin;ny<=nyMax;++ny) {
                    const size_t nRow = static_cast<size_t>(ny)*w;
                    for(int nx=nxMin;nx<=nxMax;++nx) {
                        const size_t ni = nRow + nx;
                        if(tlUnvisited[ni]){tlUnvisited[ni]=0;tlPending.push_back(HudCell{nx,ny});}
                    }
                }
            }
            if(piece.pixels<12)continue;
            piece.left+=mask.left;piece.right+=mask.left;
            piece.top+=mask.top;piece.bottom+=mask.top;
            pieces.push_back(piece);
            if(pieces.size()>1024)return false;
        }
    }
    return true;
}

inline void ClassifyDigits(const Frame& frame, const HudMask& mask, const std::vector<Piece>& pieces,
                           std::vector<Candidate>& digits,
                           std::span<const AsheAmmoDetail::GlyphTemplate> extraTemplates = {}) {
    digits.clear();
    const int minimumHeight=(std::max)(7,frame.height/180);
    const int maximumHeight=(std::max)(16,frame.height/24);
    for(size_t i=0;i<pieces.size();++i) {
        const auto& p=pieces[i];
        if(Height(p)<minimumHeight || Height(p)>maximumHeight || Width(p)>Height(p)*1.2)continue;
        digits.push_back({i,Recognize(mask,p,extraTemplates)});
    }
}

inline bool Prepare(const Frame& frame, HudMask& mask, std::vector<Piece>& pieces,
                    std::vector<Candidate>& digits,
                    std::span<const AsheAmmoDetail::GlyphTemplate> extraTemplates = {}) {
    if (!SegmentHud(frame, mask, pieces)) return false;
    ClassifyDigits(frame, mask, pieces, digits, extraTemplates);
    return true;
}

void DetectAsheAmmoSegmented(Frame& frame, const HudMask& mask, const std::vector<Piece>& pieces);
void DetectZaryaAmmoSegmented(Frame& frame, const HudMask& mask, const std::vector<Piece>& pieces);

inline void DetectHudAmmo(Frame& frame) {
    frame.asheAmmoRemaining = -1;
    frame.asheAmmoConfidence = 0.0;
    frame.zaryaAmmoRemaining = -1;
    frame.zaryaAmmoConfidence = 0.0;
    thread_local HudMask tlMask;
    thread_local std::vector<Piece> tlPieces;
    if (!SegmentHud(frame, tlMask, tlPieces)) return;
    if (tlPieces.empty()) return;
    DetectAsheAmmoSegmented(frame, tlMask, tlPieces);
    DetectZaryaAmmoSegmented(frame, tlMask, tlPieces);
}
}
