#include "DomainAdapters/ModelingGeometryEffect/UeAgentModelingGeometryEffectBoolean.h"

#include "DynamicMesh/DynamicMesh3.h"
#include "GeometryScript/MeshBooleanFunctions.h"
#include "Operations/MeshBoolean.h"
#include "UDynamicMesh.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::UAI::DomainAdapters::ModelingGeometryEffect
{
	bool TryComputeClosedSolidBoolean(const UE::Geometry::FDynamicMesh3& Target,
		const UE::Geometry::FDynamicMesh3& Operand, const FString& Operation,
		UE::Geometry::FDynamicMesh3& OutMesh, FString& Error)
	{
		using namespace UE::Geometry;
		FMeshBoolean::EBooleanOp Op;
		if (Operation == TEXT("union")) Op = FMeshBoolean::EBooleanOp::Union;
		else if (Operation == TEXT("difference")) Op = FMeshBoolean::EBooleanOp::Difference;
		else if (Operation == TEXT("intersection")) Op = FMeshBoolean::EBooleanOp::Intersect;
		else { Error = TEXT("Expected union, difference or intersection."); return false; }
		OutMesh.Clear();
		if (!Target.TriangleCount() || !Operand.TriangleCount())
		{
			if (Op == FMeshBoolean::EBooleanOp::Union) OutMesh = Target.TriangleCount() ? Target : Operand;
			else if (Op == FMeshBoolean::EBooleanOp::Difference) OutMesh = Target;
			return true;
		}
		FMeshBoolean Boolean(&Target, FTransformSRT3d::Identity(), &Operand, FTransformSRT3d::Identity(), &OutMesh, Op);
		Boolean.bPutResultInInputSpace = true;
		const bool bCompleted = Boolean.Compute();
		if (!bCompleted || (OutMesh.TriangleCount() && !OutMesh.IsClosed()))
		{
			Error = FString::Printf(TEXT("Native boolean did not form a closed volume (completed=%d, new boundary edges=%d)."),
				bCompleted, Boolean.CreatedBoundaryEdges.Num());
			return false;
		}
		if (!OutMesh.TriangleCount()) OutMesh.Clear();
		return true;
	}

	bool TryComputeModelingBoolean(const UE::Geometry::FDynamicMesh3& Target,
		const UE::Geometry::FDynamicMesh3& Operand, const FTransform& OperandToTarget,
		const FString& Operation, const bool bSimplifyOutput, UE::Geometry::FDynamicMesh3& OutMesh,
		ExecutionMutation::FExecutionMutationError& OutError)
	{
		TStrongObjectPtr<UDynamicMesh> TargetMesh(NewObject<UDynamicMesh>(GetTransientPackage()));
		TStrongObjectPtr<UDynamicMesh> OperandMesh(NewObject<UDynamicMesh>(GetTransientPackage()));
		TargetMesh->EditMesh([&](UE::Geometry::FDynamicMesh3& Mesh) { Mesh = Target; });
		OperandMesh->EditMesh([&](UE::Geometry::FDynamicMesh3& Mesh) { Mesh = Operand; });
		FGeometryScriptMeshBooleanOptions Options;
		Options.OutputTransformSpace = EGeometryScriptBooleanOutputSpace::TargetTransformSpace;
		Options.bSimplifyOutput = bSimplifyOutput;
		const EGeometryScriptBooleanOperation NativeOperation = Operation == TEXT("intersection")
			? EGeometryScriptBooleanOperation::Intersection : Operation == TEXT("difference")
			? EGeometryScriptBooleanOperation::Subtract : EGeometryScriptBooleanOperation::Union;
		UGeometryScriptLibrary_MeshBooleanFunctions::ApplyMeshBoolean(TargetMesh.Get(),
			FTransform::Identity, OperandMesh.Get(), OperandToTarget, NativeOperation, Options);
		TargetMesh->ProcessMesh([&](const UE::Geometry::FDynamicMesh3& Mesh) { OutMesh = Mesh; });
		if (OutMesh.VertexCount() == 0 || OutMesh.TriangleCount() == 0)
		{
			OutError = ExecutionMutation::FExecutionMutationError::Failure(
				TEXT("modeling_geometry_boolean_empty_result"),
				TEXT("The native boolean produced no mesh geometry."), TEXT("execution"));
			return false;
		}
		return true;
	}
}
