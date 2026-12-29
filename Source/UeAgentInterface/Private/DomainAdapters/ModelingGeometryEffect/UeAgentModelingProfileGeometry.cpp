#include "DomainAdapters/ModelingGeometryEffect/UeAgentModelingProfileGeometry.h"
#include "UeAgentJsonFields.h"

#include "CompGeom/Delaunay2.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAABBTree3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "DynamicMesh/DynamicMeshOverlay.h"
#include "DynamicMesh/MeshNormals.h"
#include "HAL/PlatformMemory.h"
#include "Intersection/ExactIntrTriangle3Triangle3.h"
#include "Math/Quat.h"
#include "Math/UnrealMathUtility.h"
#include "Math/Vector2D.h"
#include "MeshQueries.h"

#include <limits>

namespace UE::UAI::ModelingProfileGeometry
{
	using namespace UE::Geometry;

	namespace
	{
		using FJsonArray = TArray<TSharedPtr<FJsonValue>>;

		constexpr double Pi = UE_DOUBLE_PI;
		constexpr double MachineEpsilon = std::numeric_limits<double>::epsilon();
		constexpr int32 WallGroup = 1;
		constexpr int32 BaseGroup = 2;
		constexpr int32 EndGroup = 3;

		struct FProfile
		{
			FString Name;
			TArray<FVector2d> Points;
			TMap<FString, int32> SegmentStarts;
			TArray<FString> EdgeSegments;
			FVector3d Translation = FVector3d::ZeroVector;
			FQuat4d Rotation = FQuat4d::Identity;
			FVector2d LocalMin = FVector2d::ZeroVector;
			FVector2d LocalMax = FVector2d::ZeroVector;
			double Epsilon = 0;
			double Area = 0;

			FVector3d Place(const FVector2d& Point) const
			{
				return Rotation.RotateVector(FVector3d(Point.X, Point.Y, 0)) + Translation;
			}

			FVector3d Center() const
			{
				FVector2d Offset = FVector2d::ZeroVector;
				for (const FVector2d& Point : Points)
				{
					Offset += (Point - Points[0]) / Points.Num();
				}
				return Place(Points[0] + Offset);
			}

			FVector3d Normal() const
			{
				return Rotation.RotateVector(FVector3d::UpVector);
			}
		};

		bool Fail(FString& Error, const FString& Message)
		{
			Error = Message;
			return false;
		}

		template <size_t N>
		bool ReadTuple(const TSharedPtr<FJsonValue>& Value, double (&Out)[N])
		{
			const FJsonArray* Items = nullptr;
			if (!Value.IsValid() || !Value->TryGetArray(Items) || Items->Num() != static_cast<int32>(N))
			{
				return false;
			}
			for (int32 Index = 0; Index < static_cast<int32>(N); ++Index)
			{
				const TSharedPtr<FJsonValue>& Item = (*Items)[Index];
				if (!Item.IsValid() || Item->Type != EJson::Number || !Item->TryGetNumber(Out[Index])
					|| !FMath::IsFinite(Out[Index]))
				{
					return false;
				}
			}
			return true;
		}

		bool ReadPoint(const FJsonObject& Object, const TCHAR* Key, FVector2d& Point)
		{
			double Data[2];
			if (!ReadTuple(Object.TryGetField(Key), Data))
			{
				return false;
			}
			Point = FVector2d(Data[0], Data[1]);
			return true;
		}

		bool ReadPoint(const TSharedPtr<FJsonValue>& Value, FVector3d& Point)
		{
			double Data[3];
			if (!ReadTuple(Value, Data))
			{
				return false;
			}
			Point = FVector3d(Data[0], Data[1], Data[2]);
			return true;
		}

		double Cross2(const FVector2d& A, const FVector2d& B)
		{
			return A.X * B.Y - A.Y * B.X;
		}

		double Resolution(const double CoordinateScale)
		{
			return FMath::Max(1.e-10, CoordinateScale * 32.0 * MachineEpsilon);
		}

		double PointMagnitude(const FVector2d& Point)
		{
			return FMath::Max(FMath::Abs(Point.X), FMath::Abs(Point.Y));
		}

		bool ReadProfilePose(const FJsonObject& Object, FProfile& Profile, FString& Error)
		{
			if (!Object.HasField(TEXT("pose")))
			{
				return true;
			}
			const TSharedPtr<FJsonObject>* Pose = nullptr;
			if (!Object.TryGetObjectField(TEXT("pose"), Pose))
			{
				return Fail(Error, Profile.Name + TEXT(".pose must be an object containing a rigid pose."));
			}
			for (const auto& Entry : (*Pose)->Values)
			{
				if (Entry.Key != TEXT("translation_cm") && Entry.Key != TEXT("rotation_quaternion_xyzw"))
				{
					return Fail(Error, Profile.Name + TEXT(".pose has an unsupported field: ") + UaiJson::Name(Entry.Key));
				}
			}
			if ((*Pose)->HasField(TEXT("translation_cm"))
				&& !ReadPoint((*Pose)->TryGetField(TEXT("translation_cm")), Profile.Translation))
			{
				return Fail(Error, Profile.Name + TEXT(".pose.translation_cm must contain three finite numbers."));
			}
			if ((*Pose)->HasField(TEXT("rotation_quaternion_xyzw")))
			{
				double Data[4];
				if (!ReadTuple((*Pose)->TryGetField(TEXT("rotation_quaternion_xyzw")), Data))
				{
					return Fail(Error, Profile.Name + TEXT(".pose.rotation_quaternion_xyzw must contain four finite numbers."));
				}
				const FQuat4d Rotation(Data[0], Data[1], Data[2], Data[3]);
				if (!Rotation.IsNormalized())
				{
					return Fail(Error, Profile.Name + TEXT(".pose requires a unit quaternion in XYZW order."));
				}
				Profile.Rotation = Rotation.GetNormalized();
			}
			return true;
		}

		bool AppendArcSamples(const FVector2d& Start, const FVector2d& Via, const FVector2d& End,
			const double Tolerance, TArray<FVector2d>& Samples)
		{
			const FVector2d M = Via - Start;
			const FVector2d E = End - Start;
			const double Cross = Cross2(M, E);
			const double Scale = FMath::Max3(M.Length(), E.Length(), (End - Via).Length());
			const double Epsilon = Resolution(FMath::Max3(PointMagnitude(Start), PointMagnitude(Via), PointMagnitude(End)));
			if (Scale <= Epsilon || (End - Via).Length() <= Epsilon
				|| FMath::Abs(Cross) <= Scale * Epsilon)
			{
				return false;
			}

			const FVector2d CenterOffset(
				(M.SquaredLength() * E.Y - E.SquaredLength() * M.Y) / (2 * Cross),
				(M.X * E.SquaredLength() - E.X * M.SquaredLength()) / (2 * Cross));
			const double Radius = CenterOffset.Length();
			if (!FMath::IsFinite(Radius) || Radius <= Epsilon)
			{
				return false;
			}
			// Chord sagitta = 2*r*sin(angle/4)^2. Keep angular spacing bounded even at coarse tolerance.
			const double AngleStep = FMath::Min(Pi / 12,
				4 * FMath::Asin(FMath::Sqrt(FMath::Min(Tolerance / Radius / 2, 1.0))));
			if (!FMath::IsFinite(AngleStep) || Radius * AngleStep <= Epsilon)
			{
				return false;
			}
			const double Direction = Cross > 0 ? 1.0 : -1.0;
			auto AppendSpan = [&](const FVector2d& From, const FVector2d& To)
			{
				const FVector2d A = (From - Start) - CenterOffset;
				const FVector2d B = (To - Start) - CenterOffset;
				const double Begin = FMath::Atan2(A.Y, A.X);
				double Sweep = Direction * FMath::Atan2(Cross2(A, B), A.Dot(B));
				if (Sweep < 0)
				{
					Sweep += 2 * Pi;
				}
				const double Count = FMath::CeilToDouble(Sweep / AngleStep);
				if (!FMath::IsFinite(Count) || Count > MAX_int32 - Samples.Num()
					|| Count < 1)
				{
					return false;
				}
				const int32 Steps = static_cast<int32>(Count);
				for (int32 Step = 1; Step < Steps; ++Step)
				{
					const double Angle = Begin + Direction * Sweep * (static_cast<double>(Step) / Steps);
					Samples.Add(Start + (CenterOffset + Radius * FVector2d(FMath::Cos(Angle), FMath::Sin(Angle))));
				}
				Samples.Add(To);
				return true;
			};
			return AppendSpan(Start, Via) && AppendSpan(Via, End);
		}

		bool AppendBezierSamples(const FVector2d& A, const FVector2d& B, const FVector2d& C,
			const FVector2d& D, const double Tolerance, const int32 Depth, TArray<FVector2d>& Samples)
		{
			const FVector2d Chord = D - A;
			const double Length = Chord.Length();
			if (Length > 0)
			{
				const FVector2d Direction = Chord / Length;
				const FVector2d RelativeB = B - A;
				const FVector2d RelativeC = C - A;
				const double AlongB = RelativeB.Dot(Direction);
				const double AlongC = RelativeC.Dot(Direction);
				// Only flatten when the control polygon progresses along the chord.
				// A small loop or reversal must survive the flatness test.
				if (AlongB >= 0 && AlongC >= AlongB && AlongC <= Length
					&& FMath::Abs(Cross2(Direction, RelativeB)) <= Tolerance
					&& FMath::Abs(Cross2(Direction, RelativeC)) <= Tolerance)
				{
					Samples.Add(D);
					return true;
				}
			}
			if (Depth >= std::numeric_limits<double>::digits || !FMath::IsFinite(Length)
				|| (A == B && A == C && A == D))
			{
				return false;
			}
			const FVector2d AB = A + (B - A) * 0.5;
			const FVector2d BC = B + (C - B) * 0.5;
			const FVector2d CD = C + (D - C) * 0.5;
			const FVector2d ABC = AB + (BC - AB) * 0.5;
			const FVector2d BCD = BC + (CD - BC) * 0.5;
			const FVector2d Middle = ABC + (BCD - ABC) * 0.5;
			return AppendBezierSamples(A, AB, ABC, Middle, Tolerance, Depth + 1, Samples)
				&& AppendBezierSamples(Middle, BCD, CD, D, Tolerance, Depth + 1, Samples);
		}

		bool ReadSegment(const bool bLast, const FJsonObject& Object, const FVector2d& Start,
			const double Tolerance, FProfile& Profile, FString& Error)
		{
			FString Id;
			FString Kind;
			if (!Object.TryGetStringField(TEXT("id"), Id) || Id.IsEmpty() || Profile.SegmentStarts.Contains(Id)
				|| !Object.TryGetStringField(TEXT("kind"), Kind))
			{
				return Fail(Error, Profile.Name + TEXT(" requires unique nonempty segment IDs and a kind."));
			}
			const FString Context = Profile.Name + TEXT("/") + Id;
			const FVector2d From = Profile.Points.Last();
			Profile.SegmentStarts.Add(Id, Profile.Points.Num() - 1);
			if (Kind == TEXT("close"))
			{
				if (!bLast)
				{
					return Fail(Error, Context + TEXT(" must be the last segment."));
				}
				if ((From - Start).Length() <= Resolution(FMath::Max(PointMagnitude(From), PointMagnitude(Start))))
				{
					Profile.Points.Last() = Start;
				}
				else
				{
					Profile.Points.Add(Start);
					Profile.EdgeSegments.Add(Id);
				}
				return true;
			}

			FVector2d To;
			if (!ReadPoint(Object, TEXT("to"), To))
			{
				return Fail(Error, Context + TEXT(".to must contain two finite coordinates."));
			}
			const int32 Before = Profile.Points.Num();
			if (Kind == TEXT("line"))
			{
				Profile.Points.Add(To);
			}
			else if (Kind == TEXT("arc"))
			{
				FVector2d Via;
				if (!ReadPoint(Object, TEXT("via"), Via) || !AppendArcSamples(From, Via, To, Tolerance, Profile.Points))
				{
					return Fail(Error, Context + TEXT(" requires three distinct noncollinear arc points and a representable tessellation."));
				}
			}
			else if (Kind == TEXT("bezier"))
			{
				FVector2d C1;
				FVector2d C2;
				if (!ReadPoint(Object, TEXT("c1"), C1) || !ReadPoint(Object, TEXT("c2"), C2)
					|| !AppendBezierSamples(From, C1, C2, To, Tolerance, 0, Profile.Points))
				{
					return Fail(Error, Context + TEXT(" has invalid Bezier controls or cannot be resolved at the requested tolerance."));
				}
			}
			else
			{
				return Fail(Error, Context + TEXT(" has an unsupported segment kind: ") + Kind);
			}
			for (int32 Index = Before; Index < Profile.Points.Num(); ++Index)
			{
				Profile.EdgeSegments.Add(Id);
			}
			return true;
		}

		int32 SideOf(const FVector2d& A, const FVector2d& B, const FVector2d& Point, const double Epsilon)
		{
			const FVector2d Delta = B - A;
			const double SignedArea = Cross2(Delta, Point - A);
			const double Threshold = Epsilon * Delta.Length();
			return (SignedArea > Threshold) - (SignedArea < -Threshold);
		}

		bool EdgesIntersect(const FVector2d& A, const FVector2d& B, const FVector2d& C, const FVector2d& D,
			const double Epsilon)
		{
			if (FMath::Max(A.X, B.X) + Epsilon < FMath::Min(C.X, D.X)
				|| FMath::Max(C.X, D.X) + Epsilon < FMath::Min(A.X, B.X)
				|| FMath::Max(A.Y, B.Y) + Epsilon < FMath::Min(C.Y, D.Y)
				|| FMath::Max(C.Y, D.Y) + Epsilon < FMath::Min(A.Y, B.Y))
			{
				return false;
			}
			return SideOf(A, B, C, Epsilon) * SideOf(A, B, D, Epsilon) <= 0
				&& SideOf(C, D, A, Epsilon) * SideOf(C, D, B, Epsilon) <= 0;
		}

		bool ValidateProfile(FProfile& Profile, FString& Error)
		{
			TArray<FVector2d>& Points = Profile.Points;
			Profile.LocalMin = Points[0];
			Profile.LocalMax = Points[0];
			double Scale = 0;
			for (const FVector2d& Point : Points)
			{
				if (!FMath::IsFinite(Point.X) || !FMath::IsFinite(Point.Y))
				{
					return Fail(Error, Profile.Name + TEXT(" generated a nonfinite point."));
				}
				Scale = FMath::Max(Scale, PointMagnitude(Point));
			}
			Profile.Epsilon = Resolution(Scale);
			if (Points.Num() < 4 || (Points.Last() - Points[0]).Length() > Profile.Epsilon)
			{
				return Fail(Error, Profile.Name + TEXT(" must form one closed profile with at least three vertices."));
			}
			Points.Pop(EAllowShrinking::No);
			const int32 Count = Points.Num();
			for (auto& Entry : Profile.SegmentStarts)
			{
				if (Entry.Value == Count)
				{
					Entry.Value = 0;
				}
			}

			double DoubleArea = 0;
			TArray<int32> EdgeOrder;
			EdgeOrder.Reserve(Count);
			for (int32 Index = 0; Index < Count; ++Index)
			{
				const FVector2d& Point = Points[Index];
				Profile.LocalMin.X = FMath::Min(Profile.LocalMin.X, Point.X);
				Profile.LocalMin.Y = FMath::Min(Profile.LocalMin.Y, Point.Y);
				Profile.LocalMax.X = FMath::Max(Profile.LocalMax.X, Point.X);
				Profile.LocalMax.Y = FMath::Max(Profile.LocalMax.Y, Point.Y);
				const int32 Prev = Index > 0 ? Index - 1 : Count - 1;
				const int32 Next = (Index + 1) % Count;
				const FVector2d Incoming = Points[Index] - Points[Prev];
				const FVector2d Outgoing = Points[Next] - Points[Index];
				if (Outgoing.Length() <= Profile.Epsilon)
				{
					return Fail(Error, Profile.Name + TEXT("/") + Profile.EdgeSegments[Index] + TEXT(" has a zero-length sampled edge."));
				}
				if (Incoming.Dot(Outgoing) < 0 && FMath::Abs(Cross2(Incoming, Outgoing))
					<= Profile.Epsilon * FMath::Max(Incoming.Length(), Outgoing.Length()))
				{
					return Fail(Error, Profile.Name + TEXT("/") + Profile.EdgeSegments[Index] + TEXT(" doubles back at a corner."));
				}
				DoubleArea += Cross2(Points[Index] - Points[0], Points[Next] - Points[0]);
				EdgeOrder.Add(Index);
			}

			auto EdgeMinX = [&](int32 Index) { return FMath::Min(Points[Index].X, Points[(Index + 1) % Count].X); };
			EdgeOrder.Sort([&](int32 A, int32 B) { return EdgeMinX(A) < EdgeMinX(B); });
			for (int32 Left = 0; Left < Count; ++Left)
			{
				const int32 A = EdgeOrder[Left];
				const int32 B = (A + 1) % Count;
				const double MaxX = FMath::Max(Points[A].X, Points[B].X) + Profile.Epsilon;
				for (int32 Right = Left + 1; Right < Count; ++Right)
				{
					const int32 C = EdgeOrder[Right];
					if (EdgeMinX(C) > MaxX)
					{
						break;
					}
					const int32 D = (C + 1) % Count;
					if (B != C && D != A && EdgesIntersect(Points[A], Points[B], Points[C], Points[D], Profile.Epsilon))
					{
						return Fail(Error, Profile.Name + TEXT(" self-intersects or touches between segments ")
							+ Profile.EdgeSegments[A] + TEXT(" and ") + Profile.EdgeSegments[C] + TEXT("."));
					}
				}
			}
			Profile.Area = DoubleArea * 0.5;
			if (!FMath::IsFinite(DoubleArea) || FMath::Abs(DoubleArea) <= Profile.Epsilon * Profile.Epsilon)
			{
				return Fail(Error, Profile.Name + TEXT(" has no enclosed planar area."));
			}
			return true;
		}

		TSharedRef<FJsonObject> DescribeProfile(const FProfile& Profile)
		{
			const TSharedRef<FJsonObject> Facts = MakeShared<FJsonObject>();
			auto SetPoint = [&](const TCHAR* Key, const FVector2d& Point)
			{
				TArray<TSharedPtr<FJsonValue>> XY;
				XY.Add(MakeShared<FJsonValueNumber>(Point.X));
				XY.Add(MakeShared<FJsonValueNumber>(Point.Y));
				Facts->SetArrayField(Key, MoveTemp(XY));
			};
			SetPoint(TEXT("local_min_cm"), Profile.LocalMin);
			SetPoint(TEXT("local_max_cm"), Profile.LocalMax);
			SetPoint(TEXT("size_cm"), Profile.LocalMax - Profile.LocalMin);
			Facts->SetBoolField(TEXT("closed"), true);
			Facts->SetNumberField(TEXT("samples"), Profile.Points.Num());
			Facts->SetNumberField(TEXT("area_cm2"), FMath::Abs(Profile.Area));
			return Facts;
		}

		bool ReadProfile(const FJsonObject& Profiles, const FString& Name, double Tolerance, FProfile& Profile, FString& Error)
		{
			Profile.Name = TEXT("profiles.") + Name;
			const TSharedPtr<FJsonObject>* Object = nullptr;
			const FJsonArray* Segments = nullptr;
			FVector2d Start;
			if (!Profiles.TryGetObjectField(Name, Object) || !ReadPoint(**Object, TEXT("start"), Start)
				|| !(*Object)->TryGetArrayField(TEXT("segments"), Segments) || Segments->IsEmpty())
			{
				return Fail(Error, Profile.Name + TEXT(" requires a finite two-coordinate start and an ordered segment array."));
			}
			if (!ReadProfilePose(**Object, Profile, Error))
			{
				return false;
			}
			Profile.Points.Add(Start);
			for (int32 Segment = 0; Segment < Segments->Num(); ++Segment)
			{
				const TSharedPtr<FJsonValue>& Raw = (*Segments)[Segment];
				const TSharedPtr<FJsonObject>* Data = nullptr;
				if (!Raw.IsValid() || !Raw->TryGetObject(Data))
				{
					return Fail(Error, FString::Printf(TEXT("%s.segments[%d] must be an object."), *Profile.Name, Segment));
				}
				if (!ReadSegment(Segment == Segments->Num() - 1, **Data, Start, Tolerance, Profile, Error))
				{
					return false;
				}
			}
			return ValidateProfile(Profile, Error);
		}

		double MaxCoordinate(const FVector3d& P)
		{
			return FMath::Max3(FMath::Abs(P.X), FMath::Abs(P.Y), FMath::Abs(P.Z));
		}

		bool TriangleHasArea(const FDynamicMesh3& Mesh, int32 A, int32 B, int32 C)
		{
			const FVector3d P = Mesh.GetVertex(A);
			const FVector3d Q = Mesh.GetVertex(B);
			const FVector3d R = Mesh.GetVertex(C);
			const FVector3d PQ = Q - P;
			const FVector3d PR = R - P;
			const double CrossLength = PQ.Cross(PR).Length();
			const double Scale = FMath::Max3(PQ.Length(), PR.Length(), (R - Q).Length());
			const double Epsilon = Resolution(FMath::Max3(MaxCoordinate(P), MaxCoordinate(Q), MaxCoordinate(R)));
			return FMath::IsFinite(CrossLength) && CrossLength > Epsilon * Scale;
		}

		// GeometryCore treats clockwise triangles viewed from outside as outward.
		int32 AddFace(FDynamicMesh3& Mesh, int32 A, int32 B, int32 C, int32 Group)
		{
			return TriangleHasArea(Mesh, A, B, C) ? Mesh.AppendTriangle(A, C, B, Group) : INDEX_NONE;
		}

		bool AddWallQuad(FDynamicMesh3& Mesh, int32 A, int32 B, int32 C, int32 D)
		{
			const bool AC = TriangleHasArea(Mesh, A, B, C) && TriangleHasArea(Mesh, A, C, D);
			const bool BD = TriangleHasArea(Mesh, A, B, D) && TriangleHasArea(Mesh, B, C, D);
			if (AC && (!BD || (Mesh.GetVertex(A) - Mesh.GetVertex(C)).SquaredLength()
				<= (Mesh.GetVertex(B) - Mesh.GetVertex(D)).SquaredLength()))
			{
				return AddFace(Mesh, A, B, C, WallGroup) >= 0 && AddFace(Mesh, A, C, D, WallGroup) >= 0;
			}
			return BD && AddFace(Mesh, A, B, D, WallGroup) >= 0 && AddFace(Mesh, B, C, D, WallGroup) >= 0;
		}

		bool AddRing(FDynamicMesh3& Mesh, const FProfile& Profile, TArray<int32>& Vertices)
		{
			Vertices.Reserve(Profile.Points.Num());
			for (const FVector2d& Point : Profile.Points)
			{
				const FVector3d Placed = Profile.Place(Point);
				if (Placed.ContainsNaN())
				{
					return false;
				}
				Vertices.Add(Mesh.AppendVertex(Placed));
			}
			return true;
		}

		int32 NextIndex(int32 Index, int32 Count, int32 Direction)
		{
			const int32 Next = Index + Direction;
			return Next < 0 ? Count - 1 : (Next == Count ? 0 : Next);
		}

		int32 RingDistance(int32 From, int32 To, int32 Count, int32 Direction)
		{
			const int32 Steps = (To - From) * Direction;
			return Steps < 0 ? Count + Steps : Steps;
		}

		bool ReadAnchors(const FJsonObject* End, const FProfile& Base, const FProfile& Other,
			int32 BaseDirection, int32 EndDirection, TArray<FIndex2i>& Out, FString& Error)
		{
			if (!End || !End->HasField(TEXT("anchors")))
			{
				Out.Emplace(0, 0);
				return true;
			}
			const FJsonArray* Anchors = nullptr;
			if (!End->TryGetArrayField(TEXT("anchors"), Anchors) || Anchors->IsEmpty())
			{
				return Fail(Error, TEXT("end.anchors must contain at least one pair of segment IDs."));
			}
			for (int32 Index = 0; Index < Anchors->Num(); ++Index)
			{
				const TSharedPtr<FJsonValue>& Raw = (*Anchors)[Index];
				const TSharedPtr<FJsonObject>* Pair = nullptr;
				FString BaseSegment;
				FString EndSegment;
				if (!Raw.IsValid() || !Raw->TryGetObject(Pair)
					|| !(*Pair)->TryGetStringField(TEXT("base_segment"), BaseSegment)
					|| !(*Pair)->TryGetStringField(TEXT("end_segment"), EndSegment))
				{
					return Fail(Error, FString::Printf(TEXT("end.anchors[%d] requires base_segment and end_segment IDs."), Index));
				}
				const int32* BaseIndex = Base.SegmentStarts.Find(BaseSegment);
				const int32* EndIndex = Other.SegmentStarts.Find(EndSegment);
				if (!BaseIndex || !EndIndex)
				{
					return Fail(Error, FString::Printf(TEXT("end.anchors[%d] names an unknown profile segment."), Index));
				}
				if (!Out.IsEmpty())
				{
					const int32 LastBase = RingDistance(Out[0].A, Out.Last().A, Base.Points.Num(), BaseDirection);
					const int32 LastEnd = RingDistance(Out[0].B, Out.Last().B, Other.Points.Num(), EndDirection);
					if (RingDistance(Out[0].A, *BaseIndex, Base.Points.Num(), BaseDirection) <= LastBase
						|| RingDistance(Out[0].B, *EndIndex, Other.Points.Num(), EndDirection) <= LastEnd)
					{
						return Fail(Error, FString::Printf(TEXT("end.anchors[%d] reverses traversal order or repeats a boundary vertex."), Index));
					}
				}
				Out.Emplace(*BaseIndex, *EndIndex);
			}
			return true;
		}

		struct FSpan
		{
			TArray<int32> Vertices;
			TArray<double> Lengths;
		};

		FSpan RingSpan(const FDynamicMesh3& Mesh, const TArray<int32>& Ring, int32 Begin, int32 End, int32 Direction)
		{
			FSpan Span;
			Span.Vertices.Add(Ring[Begin]);
			Span.Lengths.Add(0);
			int32 Index = Begin;
			do
			{
				Index = NextIndex(Index, Ring.Num(), Direction);
				const double Length = (Mesh.GetVertex(Ring[Index]) - Mesh.GetVertex(Span.Vertices.Last())).Length();
				Span.Lengths.Add(Span.Lengths.Last() + Length);
				Span.Vertices.Add(Ring[Index]);
			}
			while (Index != End);
			return Span;
		}

		bool AddStrip(FDynamicMesh3& Mesh, const FSpan& A, const FSpan& B)
		{
			const int32 LastA = A.Vertices.Num() - 1;
			const int32 LastB = B.Vertices.Num() - 1;
			int32 I = 0;
			int32 J = 0;
			while (I < LastA || J < LastB)
			{
				const double NextA = I < LastA ? A.Lengths[I + 1] / A.Lengths.Last() : 2;
				const double NextB = J < LastB ? B.Lengths[J + 1] / B.Lengths.Last() : 2;
				if (FMath::Abs(NextA - NextB) <= 64 * MachineEpsilon)
				{
					if (!AddWallQuad(Mesh, A.Vertices[I], A.Vertices[I + 1], B.Vertices[J + 1], B.Vertices[J]))
					{
						return false;
					}
					++I;
					++J;
				}
				else if (NextA < NextB)
				{
					if (AddFace(Mesh, A.Vertices[I], A.Vertices[I + 1], B.Vertices[J], WallGroup) < 0)
					{
						return false;
					}
					++I;
				}
				else
				{
					if (AddFace(Mesh, A.Vertices[I], B.Vertices[J + 1], B.Vertices[J], WallGroup) < 0)
					{
						return false;
					}
					++J;
				}
			}
			return true;
		}

		bool AddCap(FDynamicMesh3& Mesh, const FProfile& Profile, const TArray<int32>& Ring, int32 Direction, int32 Group)
		{
			// Constrain every boundary edge, including authored collinear segment boundaries.
			TArray<FVector2d> Polygon;
			TArray<FIndex2i> Boundary;
			Polygon.Reserve(Ring.Num());
			Boundary.Reserve(Ring.Num());
			for (int32 Index = 0; Index < Ring.Num(); ++Index)
			{
				const int32 Ordered = Direction > 0 ? Index : (Ring.Num() - Index) % Ring.Num();
				Polygon.Add(Profile.Points[Ordered] - Profile.Points[0]);
				Boundary.Emplace(Index, (Index + 1) % Ring.Num());
			}
			FDelaunay2 Triangulation;
			TArray<FIndex3i> Faces;
			if (!Triangulation.Triangulate(Polygon, Boundary)
				|| !Triangulation.GetFilledTriangles(Faces, Boundary, FDelaunay2::EFillMode::Solid)
				|| Faces.Num() != Ring.Num() - 2)
			{
				return false;
			}

			auto Vertex = [&](int32 Index) { return Ring[Direction > 0 ? Index : (Ring.Num() - Index) % Ring.Num()]; };
			for (FIndex3i Face : Faces)
			{
				const double Area = Cross2(Polygon[Face.B] - Polygon[Face.A], Polygon[Face.C] - Polygon[Face.A]);
				// Cap boundary runs opposite the side wall at the base and in ring order at the end.
				const bool bDesiredCCW = Profile.Area * Direction * (Group == BaseGroup ? -1 : 1) > 0;
				if ((Area > 0) != bDesiredCCW)
				{
					Swap(Face.B, Face.C);
				}
				if (AddFace(Mesh, Vertex(Face.A), Vertex(Face.B), Vertex(Face.C), Group) < 0)
				{
					return false;
				}
			}
			return true;
		}

		bool AddRidge(FDynamicMesh3& Mesh, const FProfile& Base, const TArray<int32>& Ring, int32 Direction,
			const FVector3d& First, const FVector3d& Second)
		{
			const FVector3d Difference = Second - First;
			const double Length = Difference.Length();
			if (!FMath::IsFinite(Length) || Length <= Resolution(FMath::Max(MaxCoordinate(First), MaxCoordinate(Second))))
			{
				return false;
			}
			const int32 Count = Ring.Num();
			const FVector3d Mid = First + Difference * 0.5;
			const FVector3d Normal = Base.Normal();
			FVector3d Axis = Difference - Normal * Difference.Dot(Normal);
			if (Axis.Length() <= Length * 32 * MachineEpsilon)
			{
				Axis = Mesh.GetVertex(Ring[1]) - Mesh.GetVertex(Ring[0]);
			}
			Axis /= Axis.Length();

			TArray<double> Projections;
			Projections.Reserve(Count);
			int32 Min = 0;
			int32 Max = 0;
			for (int32 I = 0; I < Count; ++I)
			{
				Projections.Add((Mesh.GetVertex(Ring[I]) - Mid).Dot(Axis));
				if (Projections[I] < Projections[Min])
				{
					Min = I;
				}
				if (Projections[I] > Projections[Max])
				{
					Max = I;
				}
			}
			if (Min == Max)
			{
				return false;
			}
			const double Cut = Projections[Min] < 0 && Projections[Max] > 0
				? 0 : Projections[Min] + (Projections[Max] - Projections[Min]) * 0.5;

			// Two transitions between fans leave one ridge edge with two incident faces.
			auto NearestCutEdge = [&](int32 Begin, int32 End)
			{
				int32 Best = Begin;
				double BestDistance = (std::numeric_limits<double>::max)();
				for (int32 I = Begin; I != End; I = NextIndex(I, Count, Direction))
				{
					const int32 J = NextIndex(I, Count, Direction);
					const double Distance = FMath::Abs((Projections[I] + Projections[J]) * 0.5 - Cut);
					if (Distance < BestDistance)
					{
						Best = I;
						BestDistance = Distance;
					}
				}
				return Best;
			};
			const int32 CutToSecond = NearestCutEdge(Min, Max);
			const int32 CutToFirst = NearestCutEdge(Max, Min);
			const int32 Ends[] = {Mesh.AppendVertex(First), Mesh.AppendVertex(Second)};
			int32 Side = 0;
			for (int32 Step = 0, I = Min; Step < Count; ++Step, I = NextIndex(I, Count, Direction))
			{
				const int32 J = NextIndex(I, Count, Direction);
				const int32 NextSide = I == CutToSecond || I == CutToFirst ? 1 - Side : Side;
				if (AddFace(Mesh, Ring[I], Ring[J], Ends[NextSide], WallGroup) < 0
					|| (Side != NextSide && AddFace(Mesh, Ring[I], Ends[NextSide], Ends[Side], WallGroup) < 0))
				{
					return false;
				}
				Side = NextSide;
			}
			return true;
		}

		bool LoftTrianglesIntersect(FIntrTriangle3Triangle3d& Pair)
		{
			const FTriangle3d A = Pair.GetTriangle0();
			const FTriangle3d B = Pair.GetTriangle1();
			// Keep GeometryCore's fast separation test. On long walls split at an
			// authored point, almost parallel normals can produce a false overlap.
			if (!FIntrTriangle3Triangle3d::Intersects(A, B))
			{
				return false;
			}
			// The exact predicate excludes coplanar pairs by definition. For those
			// pairs keep the in-plane edge tests that already passed above.
			bool bCoplanar = false;
			return TExactIntrTriangle3Triangle3<double>::TestWithoutCoplanar(A, B, bCoplanar) || bCoplanar;
		}

		bool ValidateLoftMesh(FDynamicMesh3& Mesh, double& SignedVolume, FString& Error)
		{
			if (!Mesh.IsClosed() || !Mesh.CheckValidity(FDynamicMesh3::FValidityOptions(), EValidityCheckFailMode::ReturnOnly))
			{
				return Fail(Error, TEXT("Loft did not produce a closed, consistently oriented manifold surface."));
			}
			double CoordinateScale = 0;
			for (const FVector3d& P : Mesh.VerticesItr())
			{
				if (P.ContainsNaN())
				{
					return Fail(Error, TEXT("Loft pose generated a nonfinite vertex."));
				}
				CoordinateScale = FMath::Max(CoordinateScale, MaxCoordinate(P));
			}
			SignedVolume = TMeshQueries<FDynamicMesh3>::GetVolumeNonWatertight(Mesh);
			const double SurfaceArea = TMeshQueries<FDynamicMesh3>::GetVolumeArea(Mesh).Y;
			if (!FMath::IsFinite(SignedVolume) || !FMath::IsFinite(SurfaceArea)
				|| FMath::Abs(SignedVolume) <= SurfaceArea * Resolution(CoordinateScale))
			{
				return Fail(Error, TEXT("Loft encloses no finite volume. Check the height, end pose and anchors."));
			}

			const FDynamicMeshAABBTree3 Tree(&Mesh, true);
			// Same traversal and adjacency policy as TestSelfIntersection. A null
			// result stops at the first confirmed intersection without collecting hits.
			if (Tree.find_self_intersections(nullptr, true, LoftTrianglesIntersect, {}))
			{
				return Fail(Error, TEXT("Loft walls or caps self-intersect. Check end pose, ridge placement and anchor correspondence."));
			}
			for (const int32 Edge : Mesh.EdgeIndicesItr())
			{
				const FIndex2i Faces = Mesh.GetEdgeT(Edge);
				const double Dot = Mesh.GetTriNormal(Faces.A).Dot(Mesh.GetTriNormal(Faces.B));
				if (Dot < -1.0 + 64 * MachineEpsilon)
				{
					return Fail(Error, TEXT("Loft doubles back across a shared edge. Check end pose and anchor correspondence."));
				}
			}
			if (SignedVolume < 0)
			{
				Mesh.ReverseOrientation(false);
				SignedVolume = -SignedVolume;
			}
			return true;
		}

		bool SetLoftNormals(FDynamicMesh3& Mesh)
		{
			Mesh.EnableAttributes();
			FDynamicMeshNormalOverlay* Overlay = Mesh.Attributes()->PrimaryNormals();
			Overlay->CreateFromPredicate([&](int32, int32 A, int32 B)
			{
				return Mesh.GetTriangleGroup(A) == Mesh.GetTriangleGroup(B)
					&& Mesh.GetTriNormal(A).Dot(Mesh.GetTriNormal(B)) >= 0.7071067811865476;
			}, 0.0f);
			return FMeshNormals::QuickRecomputeOverlayNormals(Mesh);
		}
	}

	bool BuildLoft(const FJsonObject& Recipe, FDynamicMesh3& Out, FString& Error, FJsonObject& Facts)
	{
		Error.Reset();
		double Tolerance = 0.25;
		if (Recipe.HasField(TEXT("tolerance_cm")))
		{
			const TSharedPtr<FJsonValue> Value = Recipe.TryGetField(TEXT("tolerance_cm"));
			if (!Value.IsValid() || Value->Type != EJson::Number || !Value->TryGetNumber(Tolerance)
				|| !FMath::IsFinite(Tolerance) || Tolerance <= 0)
			{
				return Fail(Error, TEXT("tolerance_cm must be a finite positive chord error in centimeters."));
			}
		}
		FString BaseName;
		const TSharedPtr<FJsonObject>* Profiles = nullptr;
		if (!Recipe.TryGetStringField(TEXT("base"), BaseName) || BaseName.IsEmpty()
			|| !Recipe.TryGetObjectField(TEXT("profiles"), Profiles))
		{
			return Fail(Error, TEXT("Loft requires a profiles object and a named base profile."));
		}
		FProfile Base;
		if (!ReadProfile(**Profiles, BaseName, Tolerance, Base, Error))
		{
			return false;
		}

		const TSharedPtr<FJsonObject>* EndValue = nullptr;
		const bool bHasEnd = Recipe.HasField(TEXT("end"));
		FString Kind = TEXT("profile");
		if (bHasEnd && (!Recipe.TryGetObjectField(TEXT("end"), EndValue)
			|| !(*EndValue)->TryGetStringField(TEXT("kind"), Kind) || Recipe.HasField(TEXT("height_cm"))))
		{
			return Fail(Error, TEXT("Specify either height_cm or an end object with a kind."));
		}
		const FJsonObject* End = EndValue ? EndValue->Get() : nullptr;
		if (End && Kind != TEXT("profile") && End->HasField(TEXT("anchors")))
		{
			return Fail(Error, TEXT("end.anchors correspond between two profile boundaries and require a profile end."));
		}

		FDynamicMesh3 Mesh;
		Mesh.EnableTriangleGroups();
		TArray<int32> BaseRing;
		const int32 BaseDirection = Base.Area > 0 ? 1 : -1;
		if (!AddRing(Mesh, Base, BaseRing))
		{
			return Fail(Error, Base.Name + TEXT(" pose generated a nonfinite vertex."));
		}
		if (!AddCap(Mesh, Base, BaseRing, BaseDirection, BaseGroup))
		{
			return Fail(Error, Base.Name + TEXT(" could not be capped along its sampled boundary."));
		}

		const TSharedRef<FJsonObject> UsedProfiles = MakeShared<FJsonObject>();
		UsedProfiles->SetObjectField(BaseName, DescribeProfile(Base));
		int32 EndSamples = 0;
		int32 AnchorPairs = 0;
		if (Kind == TEXT("profile"))
		{
			FProfile Other;
			if (End)
			{
				FString EndProfileName;
				if (!End->TryGetStringField(TEXT("profile"), EndProfileName) || EndProfileName.IsEmpty())
				{
					return Fail(Error, TEXT("end.profile must name the second profile."));
				}
				if (!ReadProfile(**Profiles, EndProfileName, Tolerance, Other, Error))
				{
					return false;
				}
				UsedProfiles->SetObjectField(EndProfileName, DescribeProfile(Other));
			}
			else
			{
				const TSharedPtr<FJsonValue> Value = Recipe.TryGetField(TEXT("height_cm"));
				double Height = 0;
				if (!Value.IsValid() || Value->Type != EJson::Number || !Value->TryGetNumber(Height)
					|| !FMath::IsFinite(Height) || Height == 0)
				{
					return Fail(Error, TEXT("A loft without an end requires finite nonzero height_cm along base local +Z."));
				}
				Other = Base;
				Other.Translation += Base.Normal() * Height;
			}

			int32 EndDirection = Other.Area > 0 ? 1 : -1;
			const FVector3d BaseNormal = Base.Normal();
			const FVector3d EndNormal = Other.Normal();
			const FVector3d Travel = Other.Center() - Base.Center();
			const double BaseTravel = Travel.Dot(BaseNormal);
			const double EndTravel = Travel.Dot(EndNormal);
			const double ToleranceOfDirection = Resolution(Travel.Length());
			if ((FMath::Abs(BaseTravel) > ToleranceOfDirection && FMath::Abs(EndTravel) > ToleranceOfDirection)
				? ((BaseTravel > 0) != (EndTravel > 0)) : BaseNormal.Dot(EndNormal) < 0)
			{
				EndDirection = -EndDirection;
			}

			TArray<FIndex2i> Anchors;
			if (!ReadAnchors(End, Base, Other, BaseDirection, EndDirection, Anchors, Error))
			{
				return false;
			}
			TArray<int32> EndRing;
			if (!AddRing(Mesh, Other, EndRing))
			{
				return Fail(Error, Other.Name + TEXT(" pose generated a nonfinite vertex."));
			}
			if (!AddCap(Mesh, Other, EndRing, EndDirection, EndGroup))
			{
				return Fail(Error, Other.Name + TEXT(" could not be capped along its sampled boundary."));
			}
			for (int32 Index = 0; Index < Anchors.Num(); ++Index)
			{
				const FIndex2i From = Anchors[Index];
				const FIndex2i To = Anchors[(Index + 1) % Anchors.Num()];
				if (!AddStrip(Mesh, RingSpan(Mesh, BaseRing, From.A, To.A, BaseDirection),
					RingSpan(Mesh, EndRing, From.B, To.B, EndDirection)))
				{
					return Fail(Error, FString::Printf(TEXT("Loft span %d has a degenerate or invalid wall. Check pose and anchor alignment."), Index));
				}
			}
			EndSamples = EndRing.Num();
			AnchorPairs = Anchors.Num();
		}
		else if (Kind == TEXT("point"))
		{
			FVector3d Tip;
			if (!ReadPoint(End->TryGetField(TEXT("point_cm")), Tip))
			{
				return Fail(Error, TEXT("end.point_cm must contain three finite solid-local coordinates."));
			}
			const int32 TipIndex = Mesh.AppendVertex(Tip);
			for (int32 Index = 0; Index < BaseRing.Num(); ++Index)
			{
				if (AddFace(Mesh, BaseRing[Index], BaseRing[NextIndex(Index, BaseRing.Num(), BaseDirection)], TipIndex, WallGroup) < 0)
				{
					return Fail(Error, TEXT("Point end creates a zero-area wall or touches the base boundary."));
				}
			}
			EndSamples = 1;
		}
		else if (Kind == TEXT("ridge"))
		{
			const FJsonArray* Points = nullptr;
			FVector3d First;
			FVector3d Second;
			if (!End->TryGetArrayField(TEXT("points_cm"), Points) || Points->Num() != 2
				|| !ReadPoint((*Points)[0], First) || !ReadPoint((*Points)[1], Second))
			{
				return Fail(Error, TEXT("end.points_cm must contain two finite solid-local three-coordinate points."));
			}
			if (!AddRidge(Mesh, Base, BaseRing, BaseDirection, First, Second))
			{
				return Fail(Error, TEXT("Ridge needs two distinct points and a nondegenerate wall at each fan and transition."));
			}
			EndSamples = 2;
		}
		else
		{
			return Fail(Error, TEXT("end.kind must be profile, point or ridge."));
		}

		double Volume = 0;
		if (!ValidateLoftMesh(Mesh, Volume, Error))
		{
			return false;
		}
		if (!SetLoftNormals(Mesh))
		{
			return Fail(Error, TEXT("Loft surface normals could not be generated."));
		}
		Facts.SetStringField(TEXT("end_kind"), Kind);
		Facts.SetNumberField(TEXT("tolerance_cm"), Tolerance);
		Facts.SetNumberField(TEXT("base_sample_vertices"), BaseRing.Num());
		Facts.SetNumberField(TEXT("end_sample_vertices"), EndSamples);
		Facts.SetNumberField(TEXT("anchor_pairs"), AnchorPairs);
		Facts.SetNumberField(TEXT("volume_cm3"), Volume);
		Facts.SetBoolField(TEXT("closed"), true);
		Facts.SetObjectField(TEXT("profiles"), UsedProfiles);
		Out = MoveTemp(Mesh);
		return true;
	}

	bool BuildHemisphere(double RadiusCm, int32 LongitudeSteps, int32 LatitudeSteps, FDynamicMesh3& Out, FString& Error)
	{
		Error.Reset();
		if (!FMath::IsFinite(RadiusCm) || RadiusCm <= 0 || LongitudeSteps < 3 || LatitudeSteps < 1)
		{
			return Fail(Error, TEXT("Hemisphere requires a finite positive radius, at least three longitude steps and at least one latitude step."));
		}
		const int64 RingVertexCount = int64(LongitudeSteps) * int64(LatitudeSteps);
		if (LongitudeSteps >= MAX_uint16 - 1)
		{
			return Fail(Error, TEXT("Hemisphere pole and cap center exceed the mesh vertex reference-count range."));
		}
		// This closed mesh has 2 triangles and 3 edges per ring vertex.
		const uint64 VertexCount = RingVertexCount + 2;
		const uint64 Triangles = RingVertexCount * 2;
		const uint64 Edges = RingVertexCount * 3;
		if (Edges >= MAX_int32)
		{
			return Fail(Error, TEXT("Hemisphere edge count exceeds the mesh index range."));
		}

		// Account for the simultaneous arrays before generating any vertices. Mesh
		// adjacency payload and allocator overhead can add to this lower bound.
		const uint64 NormalElements = VertexCount + LongitudeSteps; // the cap duplicates the equator normals
		const uint64 RequiredBytes =
			VertexCount * (sizeof(FVector3d) + sizeof(uint16) + 3 * sizeof(int32)) // positions, refcounts, list heads and normal-ID maps
			+ Edges * (sizeof(FDynamicMesh3::FEdge) + sizeof(uint16) + 2 * sizeof(int32)) // edges, refcounts and two incident lists
			+ Triangles * (4 * sizeof(FIndex3i) + sizeof(uint16) + sizeof(int32)) // triplets, normal/UV overlays, refcounts and groups
			+ NormalElements * (sizeof(FVector3f) + sizeof(int32) + sizeof(uint16))
			+ RingVertexCount * sizeof(int32);
		const FPlatformMemoryStats Memory = FPlatformMemory::GetStats();
		const uint64 AvailableBytes = Memory.TotalVirtual > 0
			? FMath::Min(Memory.AvailablePhysical, Memory.AvailableVirtual) : Memory.AvailablePhysical;
		if (Memory.TotalPhysical > 0 && RequiredBytes > AvailableBytes)
		{
			return Fail(Error, FString::Printf(
				TEXT("Hemisphere requires at least %llu bytes for its mesh buffers; only %llu bytes are available."),
				static_cast<unsigned long long>(RequiredBytes), static_cast<unsigned long long>(AvailableBytes)));
		}

		FDynamicMesh3 Mesh;
		Mesh.EnableTriangleGroups();
		TArray<int32> Rings;
		Rings.Reserve(static_cast<int32>(RingVertexCount));
		for (int32 Latitude = 0; Latitude < LatitudeSteps; ++Latitude)
		{
			const double Elevation = (Pi * 0.5) * (static_cast<double>(Latitude) / LatitudeSteps);
			const double XY = RadiusCm * FMath::Cos(Elevation);
			const double Z = RadiusCm * FMath::Sin(Elevation);
			for (int32 Longitude = 0; Longitude < LongitudeSteps; ++Longitude)
			{
				const double Azimuth = (2 * Pi) * (static_cast<double>(Longitude) / LongitudeSteps);
				Rings.Add(Mesh.AppendVertex(FVector3d(XY * FMath::Cos(Azimuth), XY * FMath::Sin(Azimuth), Z)));
			}
		}
		const int32 Pole = Mesh.AppendVertex(FVector3d(0, 0, RadiusCm));
		const int32 Center = Mesh.AppendVertex(FVector3d::ZeroVector);
		for (int32 Longitude = 0; Longitude < LongitudeSteps; ++Longitude)
		{
			const int32 Next = (Longitude + 1) % LongitudeSteps;
			if (AddFace(Mesh, Center, Rings[Next], Rings[Longitude], BaseGroup) < 0)
			{
				return Fail(Error, TEXT("Hemisphere base faces are degenerate at the requested scale."));
			}
			for (int32 Latitude = 0; Latitude + 1 < LatitudeSteps; ++Latitude)
			{
				const int32 Lower = Latitude * LongitudeSteps;
				const int32 Upper = Lower + LongitudeSteps;
				if (AddFace(Mesh, Rings[Lower + Longitude], Rings[Lower + Next], Rings[Upper + Next], WallGroup) < 0
					|| AddFace(Mesh, Rings[Lower + Longitude], Rings[Upper + Next], Rings[Upper + Longitude], WallGroup) < 0)
				{
					return Fail(Error, TEXT("Hemisphere dome faces are degenerate at the requested scale."));
				}
			}
			const int32 Uppermost = (LatitudeSteps - 1) * LongitudeSteps;
			if (AddFace(Mesh, Rings[Uppermost + Longitude], Rings[Uppermost + Next], Pole, WallGroup) < 0)
			{
				return Fail(Error, TEXT("Hemisphere pole faces are degenerate at the requested scale."));
			}
		}
		if (!Mesh.IsClosed() || !Mesh.CheckValidity(FDynamicMesh3::FValidityOptions(), EValidityCheckFailMode::ReturnOnly))
		{
			return Fail(Error, TEXT("Hemisphere did not produce a closed, consistently oriented manifold surface."));
		}

		Mesh.EnableAttributes();
		FDynamicMeshNormalOverlay* Normals = Mesh.Attributes()->PrimaryNormals();
		TArray<int32> ShellNormals;
		TArray<int32> CapNormals;
		ShellNormals.Init(INDEX_NONE, Mesh.MaxVertexID());
		CapNormals.Init(INDEX_NONE, Mesh.MaxVertexID());
		for (const int32 Triangle : Mesh.TriangleIndicesItr())
		{
			const bool bCap = Mesh.GetTriangleGroup(Triangle) == BaseGroup;
			const FIndex3i Vertices = Mesh.GetTriangle(Triangle);
			TArray<int32>& Elements = bCap ? CapNormals : ShellNormals;
			FIndex3i CornerNormals;
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				const int32 Vertex = Vertices[Corner];
				int32& Element = Elements[Vertex];
				if (Element == INDEX_NONE)
				{
					const FVector3d Normal = bCap ? -FVector3d::UpVector : Mesh.GetVertex(Vertex) / RadiusCm;
					Element = Normals->AppendElement(FVector3f(Normal));
				}
				CornerNormals[Corner] = Element;
			}
			if (Normals->SetTriangle(Triangle, CornerNormals) != EMeshResult::Ok)
			{
				return Fail(Error, TEXT("Hemisphere normal topology could not be assigned."));
			}
		}
		Out = MoveTemp(Mesh);
		return true;
	}
}
