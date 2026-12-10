#pragma once
#include "Game/AimPlan.hpp"
#include <string_view>
#include <type_traits>
#pragma push_macro("min")
#pragma push_macro("max")
#undef min
#undef max
#include <rapidjson/document.h>
#include <rapidjson/writer.h>
#include <rapidjson/stringbuffer.h>
#pragma pop_macro("max")
#pragma pop_macro("min")
namespace OW::AimPlan::Json {
using Value=rapidjson::Value;
using Allocator=rapidjson::Document::AllocatorType;
template<class T> void Read(const Value& v,const char* key,T& dst) {
    if(!v.IsObject()) return; auto i=v.FindMember(key); if(i==v.MemberEnd()) return;
    const auto& x=i->value;
    if constexpr(std::is_same_v<T,bool>) { if(x.IsBool()) dst=x.GetBool(); }
    else if constexpr(std::is_integral_v<T> && std::is_signed_v<T>) { if(x.IsInt64() && x.GetInt64()>=(std::numeric_limits<T>::min)() && x.GetInt64()<=(std::numeric_limits<T>::max)()) dst=T(x.GetInt64()); }
    else if constexpr(std::is_integral_v<T>) { if(x.IsUint64() && x.GetUint64()<=uint64_t((std::numeric_limits<T>::max)())) dst=T(x.GetUint64()); }
    else if(x.IsNumber() && std::isfinite(x.GetDouble())) dst=T(x.GetDouble());
}
template<class T> void Put(Value& v,const char* key,T x,Allocator& a) {
    Value k; k.SetString(key,a); Value b;
    if constexpr(std::is_same_v<T,bool>) b.SetBool(x);
    else if constexpr(std::is_integral_v<T> && std::is_signed_v<T>) b.SetInt64(int64_t(x));
    else if constexpr(std::is_integral_v<T>) b.SetUint64(uint64_t(x));
    else b.SetDouble(x);
    v.AddMember(k,b,a);
}
inline void Text(Value& v,const char* key,const std::string& text,Allocator& a) {
    Value k,b; k.SetString(key,a); b.SetString(text.c_str(),rapidjson::SizeType(text.size()),a); v.AddMember(k,b,a);
}
inline void ReadIds(const Value& v,const char* key,std::vector<uint64_t>& ids) {
    if(!v.IsObject()||!v.HasMember(key)||!v[key].IsArray()) return;
    ids.clear(); for(const auto& x:v[key].GetArray()) { if(ids.size()>=kMaxHeroes) break; if(x.IsUint64()&&x.GetUint64()) ids.push_back(x.GetUint64()); }
}
inline void PutIds(Value& v,const char* key,const std::vector<uint64_t>& ids,Allocator& a) {
    Value list(rapidjson::kArrayType); for(auto id:ids) list.PushBack(id,a);
    Value k; k.SetString(key,a); v.AddMember(k,list,a);
}
inline Motion ReadMotion(const Value& v,Motion m={}) {
    Read(v,"responseX1",m.responseCurve.x1); Read(v,"responseY1",m.responseCurve.y1);
    Read(v,"responseX2",m.responseCurve.x2); Read(v,"responseY2",m.responseCurve.y2);
    Read(v,"responseCurveProportionalMode",m.responseCurveProportionalMode);
    Read(v,"method",m.method);
    Read(v,"angularSpeedScale",m.angularSpeedScale);
    Read(v,"pidP",m.pidP);
    Read(v,"pidI",m.pidI);
    Read(v,"pidD",m.pidD);
    Read(v,"pidMaxIntegral",m.pidMaxIntegral);
    Read(v,"pidDeadzone",m.pidDeadzone);
    Read(v,"bezierControlPoints",m.bezierControlPoints);
    Read(v,"bezierCurvature",m.bezierCurvature);
    Read(v,"bezierSpeed",m.bezierSpeed);
    Read(v,"hybridConstantSpeedDeg",m.hybridConstantSpeedDeg);
    Read(v,"hybridMaxSpeedDeg",m.hybridMaxSpeedDeg);
    Read(v,"hybridAccelerationDeg",m.hybridAccelerationDeg);
    Read(v,"hybridDecelerationDeg",m.hybridDecelerationDeg);
    Read(v,"hybridNearRadiusDeg",m.hybridNearRadiusDeg);
    Read(v,"hybridTargetMotionGain",m.hybridTargetMotionGain);
    Read(v,"hybridSuddenMotionBoost",m.hybridSuddenMotionBoost);
    Read(v,"hybridDeadzoneDeg",m.hybridDeadzoneDeg);
    NormalizeMotion(m); return m;
}
inline Value MotionJson(const Motion& m,Allocator& a) {
    Value v(rapidjson::kObjectType);
    Put(v,"responseX1",m.responseCurve.x1,a); Put(v,"responseY1",m.responseCurve.y1,a);
    Put(v,"responseX2",m.responseCurve.x2,a); Put(v,"responseY2",m.responseCurve.y2,a);
    Put(v,"responseCurveProportionalMode",m.responseCurveProportionalMode,a);
    Put(v,"method",m.method,a);
    Put(v,"angularSpeedScale",m.angularSpeedScale,a);
    Put(v,"pidP",m.pidP,a);
    Put(v,"pidI",m.pidI,a);
    Put(v,"pidD",m.pidD,a);
    Put(v,"pidMaxIntegral",m.pidMaxIntegral,a);
    Put(v,"pidDeadzone",m.pidDeadzone,a);
    Put(v,"bezierControlPoints",m.bezierControlPoints,a);
    Put(v,"bezierCurvature",m.bezierCurvature,a);
    Put(v,"bezierSpeed",m.bezierSpeed,a);
    Put(v,"hybridConstantSpeedDeg",m.hybridConstantSpeedDeg,a);
    Put(v,"hybridMaxSpeedDeg",m.hybridMaxSpeedDeg,a);
    Put(v,"hybridAccelerationDeg",m.hybridAccelerationDeg,a);
    Put(v,"hybridDecelerationDeg",m.hybridDecelerationDeg,a);
    Put(v,"hybridNearRadiusDeg",m.hybridNearRadiusDeg,a);
    Put(v,"hybridTargetMotionGain",m.hybridTargetMotionGain,a);
    Put(v,"hybridSuddenMotionBoost",m.hybridSuddenMotionBoost,a);
    Put(v,"hybridDeadzoneDeg",m.hybridDeadzoneDeg,a);
    return v;
}
inline int ParseRuleMeasure(const Value& v) {
    if (v.IsInt64()) return int(v.GetInt64());
    if (v.IsString()) {
        const std::string_view name(v.GetString(), v.GetStringLength());
        if (name == "hero") return static_cast<int>(RuleMeasure::Hero);
        if (name == "full_health") return static_cast<int>(RuleMeasure::FullHealth);
        if (name == "visible") return static_cast<int>(RuleMeasure::Visible);
        if (name == "health") return static_cast<int>(RuleMeasure::Health);
        if (name == "distance") return static_cast<int>(RuleMeasure::Distance);
        if (name == "angle") return static_cast<int>(RuleMeasure::Angle);
    }
    return 0;
}
inline void ReadRules(const Value& v, const char* key, std::vector<SelectionRule>& dst, bool& found) {
    found = false;
    if (!v.IsObject() || !v.HasMember(key) || !v[key].IsArray()) return;
    found = true;
    dst.clear();
    for (const auto& x : v[key].GetArray()) {
        if (dst.size() >= kMaxSelectionRules) break;
        if (!x.IsObject()) continue;
        SelectionRule r{};
        if (x.HasMember("measure")) r.measure = ParseRuleMeasure(x["measure"]);
        else Read(x, "predicate", r.measure);
        ReadIds(x, "heroes", r.heroes);
        Read(x, "minValue", r.minValue); Read(x, "maxValue", r.maxValue);
        Read(x, "lo", r.minValue); Read(x, "hi", r.maxValue);
        NormalizeRule(r);
        dst.push_back(std::move(r));
    }
}
inline void PutRules(Value& v, const char* key, const std::vector<SelectionRule>& rules, Allocator& a) {
    Value list(rapidjson::kArrayType);
    for (const auto& r : rules) {
        Value x(rapidjson::kObjectType);
        Put(x, "measure", r.measure, a);
        PutIds(x, "heroes", r.heroes, a);
        Put(x, "minValue", r.minValue, a);
        Put(x, "maxValue", r.maxValue, a);
        list.PushBack(x, a);
    }
    Value k; k.SetString(key, a); v.AddMember(k, list, a);
}
inline Plan ReadPlan(const Value& v) {
    Plan p; if(!v.IsObject()) return p;
    auto& s=p.selection;
    Read(v,"mode",s.mode); Read(v,"predicate",s.predicate); ReadIds(v,"heroes",s.heroes);
    bool hasOnlyRules = false, hasPreferRules = false;
    ReadRules(v, "onlyRules", s.onlyRules, hasOnlyRules);
    ReadRules(v, "preferRules", s.preferRules, hasPreferRules);
    if (hasOnlyRules && s.onlyRules.empty() && s.mode == 2) s.mode = 0;
    if (hasPreferRules && s.preferRules.empty() && s.mode == 1) s.mode = 0;
    Read(v,"angleWeight",s.angleWeight); Read(v,"distanceWeight",s.distanceWeight); Read(v,"healthWeight",s.healthWeight);
    Read(v,"minHealth",s.minHealth); Read(v,"maxHealth",s.maxHealth);
    Read(v,"overrideMotion",p.overrideMotion); if(v.HasMember("motion")) p.motion=ReadMotion(v["motion"]);
    if(v.HasMember("groups")&&v["groups"].IsArray()) for(const auto& x:v["groups"].GetArray()) {
        if(p.groups.size()>=kMaxGroups) break; if(!x.IsObject()) continue;
        Group g; Read(x,"id",g.id); if(x.HasMember("name")&&x["name"].IsString()) g.name=x["name"].GetString();
        ReadIds(x,"heroes",g.heroes);
        Read(x,"overrideLimits",g.overrideLimits); Read(x,"overrideAimPoint",g.overrideAimPoint); Read(x,"overrideMotion",g.overrideMotion);
        Read(x,"minDistance",g.limits.minDistance); Read(x,"maxDistance",g.limits.maxDistance); Read(x,"fov",g.limits.fov);
        Read(x,"minHealth",g.limits.minHealth); Read(x,"maxHealth",g.limits.maxHealth);
        Read(x,"boneMask",g.point.boneMask); Read(x,"predictionMode",g.point.predictionMode);
        if(x.HasMember("motion")) g.motion=ReadMotion(x["motion"]);
        p.groups.push_back(std::move(g));
    }
    Normalize(p); return p;
}
inline Value PlanJson(const Plan& input,Allocator& a) {
    Plan p=input; Normalize(p); Value v(rapidjson::kObjectType); const auto& s=p.selection;
    Put(v,"version",2,a); Put(v,"mode",s.mode,a); Put(v,"predicate",s.predicate,a); PutIds(v,"heroes",s.heroes,a);
    if (!s.onlyRules.empty()) PutRules(v,"onlyRules",s.onlyRules,a);
    if (!s.preferRules.empty()) PutRules(v,"preferRules",s.preferRules,a);
    Put(v,"angleWeight",s.angleWeight,a); Put(v,"distanceWeight",s.distanceWeight,a); Put(v,"healthWeight",s.healthWeight,a);
    Put(v,"minHealth",s.minHealth,a); Put(v,"maxHealth",s.maxHealth,a); Put(v,"overrideMotion",p.overrideMotion,a);
    v.AddMember("motion",MotionJson(p.motion,a),a);
    Value groups(rapidjson::kArrayType); for(const auto& g:p.groups) {
        Value x(rapidjson::kObjectType); Put(x,"id",g.id,a); Text(x,"name",g.name,a); PutIds(x,"heroes",g.heroes,a);
        Put(x,"overrideLimits",g.overrideLimits,a); Put(x,"overrideAimPoint",g.overrideAimPoint,a); Put(x,"overrideMotion",g.overrideMotion,a);
        Put(x,"minDistance",g.limits.minDistance,a); Put(x,"maxDistance",g.limits.maxDistance,a); Put(x,"fov",g.limits.fov,a);
        Put(x,"minHealth",g.limits.minHealth,a); Put(x,"maxHealth",g.limits.maxHealth,a);
        Put(x,"boneMask",g.point.boneMask,a); Put(x,"predictionMode",g.point.predictionMode,a);
        x.AddMember("motion",MotionJson(g.motion,a),a); groups.PushBack(x,a);
    }
    v.AddMember("groups",groups,a); return v;
}
inline std::string Encode(const Plan& p) {
    rapidjson::Document d; auto v=PlanJson(p,d.GetAllocator()); rapidjson::StringBuffer b;
    rapidjson::Writer<rapidjson::StringBuffer> w(b); v.Accept(w); return {b.GetString(),b.GetSize()};
}
inline Plan Decode(const std::string& s) {
    if(s.size()>262144) return {}; rapidjson::Document d; d.Parse(s.c_str()); return d.HasParseError()?Plan{}:ReadPlan(d);
}
} // namespace OW::AimPlan::Json
