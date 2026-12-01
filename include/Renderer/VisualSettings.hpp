#pragma once
#include <imgui.h>
#include "Game/WorldObjectIds.hpp"
#include <array>
#include <cstdint>
#include <string>

namespace V2::VisualSettings {
enum class Element:int {Box,Name,BattleTag,Health,Resources,Distance,Skeleton,Avatar,Skills,Ultimate,Prediction,Hitbox,Offscreen,Snapline,EyeRay,Crosshair,CenterArrow,Count};
inline constexpr std::array<const char*,int(Element::Count)> kElementNames{
    "Box","Hero Name","BattleTag","Health Bar","Health Bar 2","Distance","Skeleton","Hero Avatar",
    "World Skill Cooldowns","Ultimate Charge","Prediction point","Hitbox wireframe","Direction indicator","Snapline","Eye Ray","Crosshair","On-screen arrows"};
struct Style {
    ImVec4 visible{1,1,1,1},hidden{1,.25f,.3f,1},target{1,.85f,.2f,1},ally{.3f,1,.6f,1};
    float size=14,thickness=1.5f,radius=160,offsetX=0,offsetY=0;
};
struct HitboxPalette {
    explicit HitboxPalette(float alpha)
        : critical(1.f, 64.f/255.f, 32.f/255.f, alpha),
          ordinary(1.f, 1.f, 0.f, alpha),
          unknown(165.f/255.f, 175.f/255.f, 186.f/255.f, alpha),
          criticalHidden(0.76f, 0.14f, 0.22f, alpha),
          ordinaryHidden(0.85f, 0.62f, 0.14f, alpha),
          unknownHidden(0.47f, 0.51f, 0.57f, alpha),
          criticalAlly(0.22f, 0.92f, 0.86f, alpha),
          ordinaryAlly(0.30f, 1.f, 0.60f, alpha),
          unknownAlly(0.45f, 0.78f, 0.72f, alpha) {}
    ImVec4 critical, ordinary, unknown;
    ImVec4 criticalHidden, ordinaryHidden, unknownHidden;
    ImVec4 criticalAlly, ordinaryAlly, unknownAlly;
};
using WorldObjects::ObjectType;
using WorldObjects::kObjects;
using WorldObjects::ObjectIndex;
struct World {
    bool enabled=false,box=false,name=true,icon=true,distance=true;
    bool hideTeam=false,health=false,healthText=false,deployables=true,projectiles=true;
    float maxDistance=150,size=18,iconSize=24;
    std::array<bool,kObjects.size()> types{};
    std::array<ImVec4,kObjects.size()> colors=[] {std::array<ImVec4,kObjects.size()> values;values.fill(ImVec4(.8f,.9f,1,1));return values;}();
};
struct Radar {
    float radius=164,rangeM=91,markerSize=16,backgroundAlpha=.7f;
    bool allies=true,rotate=true;
    ImVec4 enemy{.94f,.35f,.37f,1},ally{.41f,.88f,.55f,1};
};
enum class CrosshairStyle:int {
    Circle,Cross,CircleAndCross,Dot,Square,FourDots,T,
    CrossAndDot,CircleAndDot,Brackets,Diamond,XShape,
    Count
};
inline constexpr std::array<const char*,int(CrosshairStyle::Count)> kCrosshairStyleNames{
    "Circle","Cross","Circle + Cross","Dot","Square","Four Dots","T",
    "Cross + Dot","Circle + Dot","Brackets","Diamond","X-Shape"};
struct CrosshairSettings {
    int style=int(CrosshairStyle::CircleAndCross);
    ImVec4 color{1,1,1,1},outlineColor{0,0,0,.9f};
    bool outline=true;
    float size=16,thickness=1.5f,gap=4,dotSize=4,outlineThickness=1,rotation=0,offsetX=0,offsetY=0;
};
enum class IndicatorOrbit:int {Ring=0,ScreenEdge=1,Count};
enum class IndicatorScope:int {OffscreenOnly=0,BehindOnly=1,AllTargets=2,Count};
struct DirectionIndicatorSettings {
    int orbit=int(IndicatorOrbit::Ring);
    int scope=int(IndicatorScope::OffscreenOnly);
    bool scaleByDistance=true;
    bool clampToCanvas=true;
    bool showDistance=false;
    bool showAvatar=false;
    float avatarSize=20.0f;
};
struct Settings {
    bool enabled=true,enemies=true,allies=true,visibleOnly=false,dynamicFont=false;
    bool worldUltimate=false,prediction=false,offscreen=false,centerArrow=false;
    int boxType=0,nameType=0;
    int healthBarStyle=1;
    // Independent native hitbox layers. Legacy hitboxMode is read only during migration.
    bool hitboxContour=false;
    bool hitboxFill=false;
    bool hitboxFillAllies=false;
    bool hitboxFillByClass=false;
    HitboxPalette hitboxWireColors{.70f};
    HitboxPalette hitboxFillColors{.20f};
    Style hitboxContourStyle=[] { Style value; value.visible=ImVec4(1.f,.85f,.2f,1.f); value.hidden=ImVec4(1.f,.25f,.3f,1.f); return value; }();
    Style hitboxFillStyle=[] { Style value; value.visible=ImVec4(1.f,.15f,.2f,.18f); value.hidden=ImVec4(.65f,.1f,.2f,.18f); value.ally=ImVec4(.3f,1.f,.6f,.18f); value.target=ImVec4(1.f,.85f,.2f,.22f); return value; }();
    CrosshairSettings crosshair;
    DirectionIndicatorSettings indicator;
    std::array<Style,int(Element::Count)> elements=[] {std::array<Style,int(Element::Count)> values{};
        values[int(Element::Avatar)].size=24;values[int(Element::Skills)].size=18;
        values[int(Element::Offscreen)].size=12;values[int(Element::Offscreen)].radius=160;
        values[int(Element::CenterArrow)].size=12;values[int(Element::CenterArrow)].radius=160;
        values[int(Element::Health)].visible=ImVec4(.2f,1,.35f,1);return values;}();
    float infoX=0,infoY=0,infoScale=1;
    World world;
    Radar radar;
    std::string font="C:/Windows/Fonts/consola.ttf",chineseFont="C:/Windows/Fonts/msyh.ttc";
    bool pauseOnChat=false,pauseOnFocusLoss=false;
};
inline ImVec4 Color(const Style& style,bool enemy,bool visible,bool selected=false) {
    return selected?style.target:!enemy?style.ally:visible?style.visible:style.hidden;
}
}
