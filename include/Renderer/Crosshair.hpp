#pragma once
#include "Renderer/VisualSettings.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace V2::VisualSettings {
enum class CrosshairPrimitiveKind:uint8_t {Line,Circle};
struct CrosshairPrimitive {
    CrosshairPrimitiveKind kind=CrosshairPrimitiveKind::Line;
    float x1=0,y1=0,x2=0,y2=0,radius=0;
    bool filled=false;
};

template<class Emit>
inline void ForEachCrosshairPrimitive(const CrosshairSettings& settings,float centerX,float centerY,Emit&& emit) {
    const float half=(std::max)(1.0f,settings.size*.5f);
    const float gap=(std::max)(0.0f,settings.gap);
    const float dotRadius=(std::max)(.5f,settings.dotSize*.5f);
    const float rotDeg=std::isfinite(settings.rotation)?std::fmod(settings.rotation,360.0f):0.0f;
    const bool rotated=std::fabs(rotDeg)>0.01f;
    const float rad=rotated?(rotDeg*0.017453292519943295f):0.0f;
    const float c=rotated?std::cos(rad):1.0f;
    const float s=rotated?std::sin(rad):0.0f;
    auto rotX=[&](float x,float y){return rotated?(x*c-y*s):x;};
    auto rotY=[&](float x,float y){return rotated?(x*s+y*c):y;};
    auto line=[&](float x1,float y1,float x2,float y2){
        emit(CrosshairPrimitive{CrosshairPrimitiveKind::Line,
            centerX+rotX(x1,y1),centerY+rotY(x1,y1),
            centerX+rotX(x2,y2),centerY+rotY(x2,y2),0,false});
    };
    auto circle=[&](float x,float y,float radius,bool filled){
        emit(CrosshairPrimitive{CrosshairPrimitiveKind::Circle,
            centerX+rotX(x,y),centerY+rotY(x,y),0,0,radius,filled});
    };
    auto cross=[&](bool separated){
        const float inner=separated?(std::min)(gap,half):0.0f;
        line(-half,0,-inner,0);line(inner,0,half,0);line(0,-half,0,-inner);line(0,inner,0,half);
    };
    const int style=std::clamp(settings.style,0,int(CrosshairStyle::Count)-1);
    switch(static_cast<CrosshairStyle>(style)) {
    case CrosshairStyle::Circle: circle(0,0,half,false); break;
    case CrosshairStyle::Cross: cross(true); break;
    case CrosshairStyle::CircleAndCross: circle(0,0,half,false); cross(true); break;
    case CrosshairStyle::Dot: circle(0,0,dotRadius,true); break;
    case CrosshairStyle::Square:
        line(-half,-half,half,-half);line(half,-half,half,half);line(half,half,-half,half);line(-half,half,-half,-half);break;
    case CrosshairStyle::FourDots:
        circle(-gap-dotRadius,-gap-dotRadius,dotRadius,true);circle(gap+dotRadius,-gap-dotRadius,dotRadius,true);
        circle(-gap-dotRadius,gap+dotRadius,dotRadius,true);circle(gap+dotRadius,gap+dotRadius,dotRadius,true);break;
    case CrosshairStyle::T:
        line(-half,-half*.35f,half,-half*.35f);line(0,-half*.35f,0,half);break;
    case CrosshairStyle::CrossAndDot:
        cross(true);
        circle(0,0,dotRadius,true);
        break;
    case CrosshairStyle::CircleAndDot:
        circle(0,0,half,false);
        circle(0,0,dotRadius,true);
        break;
    case CrosshairStyle::Brackets: {
        const float bracketY=half*1.2f;
        const float hook=(std::max)(2.0f,settings.thickness*2.0f);
        const float outer=half+hook;
        // Left bracket [
        line(-outer,-bracketY,-outer,bracketY);
        line(-outer,-bracketY,-half,-bracketY);
        line(-outer,bracketY,-half,bracketY);
        // Right bracket ]
        line(outer,-bracketY,outer,bracketY);
        line(half,-bracketY,outer,-bracketY);
        line(half,bracketY,outer,bracketY);
        break;
    }
    case CrosshairStyle::Diamond:
        line(0,-half,half,0);line(half,0,0,half);line(0,half,-half,0);line(-half,0,0,-half);
        break;
    case CrosshairStyle::XShape: {
        constexpr float kInvSqrt2=0.7071067811865475f;
        const float outer=half*kInvSqrt2;
        const float inner=(std::min)(gap,half)*kInvSqrt2;
        if(inner<=0.01f) {
            line(-outer,-outer,outer,outer);
            line(-outer,outer,outer,-outer);
        } else {
            line(-outer,-outer,-inner,-inner);
            line(inner,inner,outer,outer);
            line(-outer,outer,-inner,inner);
            line(inner,-inner,outer,-outer);
        }
        break;
    }
    default: break;
    }
}
}
