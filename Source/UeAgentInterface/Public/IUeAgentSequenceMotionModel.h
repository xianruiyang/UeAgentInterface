#pragma once

#include "Features/IModularFeature.h"
#include "UObject/NameTypes.h"
#include "Templates/SharedPointer.h"

class FJsonObject;

/** Register under FeatureName(). Describe and Solve run synchronously on the editor game thread.
 *  All input data, including nested JSON objects, is read-only and borrowed for the duration of Solve.
 *  Describe supplies id, version, roles (path/timing/follow) and params. Omitting inputs preserves
 *  the Rig contract: scope, rig, intent, boundary, constraints -> samples [{tick,value}] and optional issues.
 *
 *  Opt into the bone contract with inputs.bone = {}. Add inputs.rig = {} to serve both domains.
 *  Bone applicability may restrict skeletons/meshes/definitions/channels (string arrays), min_seconds,
 *  max_seconds, and required_bones[name] = {parent?, components?}. Bone params describe named fields
 *  with type (number/integer/string/boolean), required?, numeric min/max or string choices.
 *
 *  Bone Solve receives input="bone", scope.{subject,clock,axes,binding_alias}, skeleton (native parent
 *  indices, local frames and independent coordinates), frozen (native clips, pose samples and retained
 *  intervals), intent, boundary, constraints and params. Times are reduced exact seconds as
 *  {numerator:"n",denominator:"d"}. Return the unchanged subject and clock, interpolation and samples.
 *  Path: {key?,arc,value,stop?} in cumulative physical arc; preserve every original key in order.
 *  Timing: {seconds,value} where value is monotone arc on intent.path, meeting locked key times.
 *  Follow: {seconds,value} for the single requested independent bone coordinate. Quaternion values
 *  are xyzw, scales positive multipliers. Linear interpolation uses shortest geodesics for rotations
 *  and logarithms for scales. Timing also accepts quintic_ease. Both have defined one-sided
 *  derivatives at knots; linear arc rates use cm, degrees or log multiplier per second.
 *  A provider can instead return issues [{field,message}]. Accepted results remain IK candidates.
 */
class UEAGENTINTERFACE_API IUeAgentSequenceMotionModel : public IModularFeature
{
public:
	static FName FeatureName() { return TEXT("UAISequenceMotionModel"); }
	virtual TSharedRef<FJsonObject> Describe() const = 0;
	virtual TSharedRef<FJsonObject> Solve(const FJsonObject& Request) const = 0;
};
