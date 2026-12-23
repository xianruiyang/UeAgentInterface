#pragma once

#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactPressure.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSheetTangent.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Residual budgets in the simulation's SI units. These stop iteration,
// never move a bound or replace a measured error by zero. Integrating a
// locked step is stricter than acquiring it. The entrance budgets are
// below the smallest positional and angular asset tolerances.
struct FMotionResolution
{
	static constexpr double Distance=1.e-5; // 0.01 mm
	static constexpr double Angle=1.e-5;    // rad
	static constexpr double Region=1.e-6;   // dimensionless joint surface
	static constexpr double EntryPosition=5.e-5;  // 0.05 mm per locked subspace
	static constexpr double EntryRotation=5.e-4;  // rad, shortest rotation
	static double EntryRatio(double Metres,double Radians)
	{
		return FMath::Max(Metres/EntryPosition,Radians/EntryRotation);
	}
	static double RowRate(double H,double Budget)
	{
		// Per-second residual and half a local integration budget.
		// A unitless ellipsoid error is not a distance in metres.
		return FMath::Min(.001,.5*Budget/H);
	}
};

/** Spatial velocity field evaluated at an arbitrary origin, SI. */
struct FTwist
{
	FVector Linear = FVector::ZeroVector;
	FVector Angular = FVector::ZeroVector;
	FVector At(const FVector& P) const { return Linear + (Angular ^ P); }
	void Add(const FTwist& Other, double Scale)
	{
		Linear += Other.Linear*Scale;
		Angular += Other.Angular*Scale;
	}
};

struct FAxis
{
	int32 Node = INDEX_NONE;
	bool Slide = false;
	int32 Dimension = 0;
	double K = 0., D = 0., Rest = 0.;
	int32 Offset=0, Depth=0, Block=INDEX_NONE;
};

// A dependent surface has no independent momentum or motor. Its
// affine coordinate is pulled back to the existing mechanical axes.
struct FDependentLink
{
	struct FGains { int Index; double Gain; };
	TArray<FGains,TInlineAllocator<2>> Terms;
	double Offset=0.;
	int Parent=INDEX_NONE;
	int Slide=INDEX_NONE;
	double Rate(TConstArrayView<double> V) const
	{
		double D=0.;
		for (const auto& A:Terms) D+=A.Gain*V[A.Index];
		return D;
	}
	double Value(TConstArrayView<double> Q) const { return Offset+Rate(Q); }
};

/** The inertia path excludes dependent links. */
struct FLink
{
	int32 Parent = INDEX_NONE;
	FTransform Rest = FTransform::Identity;
	FQuat Basis = FQuat::Identity;
	// Coordinates present in the incoming pose but absent from the
	// physical model remain constant in the joint chart. Compose them
	// before exponentiation, never as an extra post-rotation.
	FVector FixedTurn=FVector::ZeroVector,FixedSlide=FVector::ZeroVector;
	FTwist Velocity;
	bool Tangent=false;
	int32 FreeTree=INDEX_NONE;
	EJointRotation Rotation = EJointRotation::Fixed;
	TArray<int32,TInlineAllocator<6>> Axes;
	TArray<int32> Path;
	int32 Map=INDEX_NONE, Chain=INDEX_NONE;
};

struct FFreeTree
{
	int32 Root=INDEX_NONE;
	TArray<int32> Parts;
};
struct FCentroid
{
	double Mass=0.;
	FVector Linear=FVector::ZeroVector,Angular=FVector::ZeroVector,Center=FVector::ZeroVector;
	bool Boundary=false;
	bool Unloaded() const { return !Boundary && Mass>0.; }
};

struct FModel
{
	TArray<FLink> Links;
	TArray<FAxis> Axes;
	TArray<FBody> Bodies;
	TArray<FElasticTerm> Elements;
	TArray<FDependentLink> Dependent;
	TArray<int32> CoupledMass;
	TArray<FSheet> Sheets;
	TArray<FFreeTree> FreeTrees;
	// Constant sparsity of inverse inertia. A fixed base can have several
	// independent branches. Every free base couples all of its branches.
	TArray<TArray<int32>> Blocks;
	int32 Slots=0;
	int32 AddLink(int32 Parent, const FTransform& Rest);
	int32 AddAxis(int32 Link, bool Slide, int32 Dimension);
	void Finalize();
};

struct FState
{
	TArray<double> Q, V;
	TArray<double> Unwrapped;
	bool operator==(const FState&) const = default;
	void Reset(int32 Size) { Q.Init(0., Size); V.Init(0., Size); Unwrapped.Reset(); }
};

struct FLoad
{
	// Linear force at the COM and free moment about the COM, expressed in world axes.
	FVector Force = FVector::ZeroVector, Moment = FVector::ZeroVector;
	FVector Impulse = FVector::ZeroVector, Spin = FVector::ZeroVector;
	FVector GravityForce=FVector::ZeroVector,GravityMoment=FVector::ZeroVector;
};

struct FPoint
{
	FVector P = FVector::ZeroVector, V = FVector::ZeroVector;
	FQuat Basis = FQuat::Identity;
};

// Direct, independent coordinates with constant asymmetric radii. Other
// surfaces still use the compiled scalar expressions and boundary tangents.
struct FJointEllipsoid
{
	int32 Count=0;
	int32 Column[3]{};
	double Center[3]{},Negative[3]{},Positive[3]{};
	double Inverse(int K,double X) const { return X<0. ? Negative[K] : Positive[K]; }
	double Error(const FState& S,double H,TConstArrayView<double> V) const
	{
		double D=0.;
		for (int K=0;K<Count;++K)
		{
			const int A=Column[K];
			const double X=(S.Q[A]-Center[K])+H*V[A];
			D+=FMath::Square(X*Inverse(K,X));
		}
		// The sign alone is used to wake inactive rows.
		if (FMath::Abs(D-1.)<=2.e-14) return 0.;
		return (D-1.)/((FMath::Sqrt(D)+1.)*H);
	}
};
// A sampled, piecewise affine stop between two independent scalar axes.
// A knot has two incident normals. Keep the actual graph available even
// when a predictor has linearized it on the wrong side of the knot.
struct FJointEnvelope
{
	int Rule,Side,Output,Input;
	bool Lower,Monotone;
	TArray<FVector2D> Knots;
	const FJointEnvelope* Original=nullptr;
	double LeftX=0.,LeftY=0.,LeftSlope=0.,RightSlope=0.;
	void Visibility(double X0,double Y0,FJointEnvelope& Out) const;
	double Sign() const { return Lower?1.:-1.; }
	bool Contains(int Piece,double X) const
	{
		return Piece>=0 && (!Piece || X>=Knots[Piece-1].X) && (Piece==Knots.Num() || X<=Knots[Piece].X);
	}
	int Find(double X) const
	{
		int L=0,H=Knots.Num();
		while (L<H)
		{
			const int M=(L+H)/2;
			if (Knots[M].X<=X) L=M+1; else H=M;
		}
		return L;
	}
	double Slope(int I) const
	{
		return !I?LeftSlope:I==Knots.Num()?RightSlope:(Knots[I].Y-Knots[I-1].Y)/(Knots[I].X-Knots[I-1].X);
	}
	double Value(int I,double X) const
	{
		const auto& A=Knots[I?I-1:0];
		return A.Y+Slope(I)*(X-A.X);
	}
};
struct FEntry { int32 Column; double Value; };
struct FRow
{
	enum class ECategory : uint8 { Limit, Retained, Lock, Contact, Friction };
	ECategory Category=ECategory::Limit;
	bool LockSpin=false;
	const FJointEllipsoid* Region=nullptr;
	const FJointEnvelope* Envelope=nullptr;
	int32 Piece=INDEX_NONE;
	TArray<FEntry,TInlineAllocator<6>> J;
	double Target = 0., BoundarySpeed = 0.;
	bool Bilateral = false;
	double Impulse = 0., Seed=0., Impact=0.;
	double SoftSlope=0.; // normal d(relative speed residual)/d(impulse)
	FPressureColumn Pad;
	bool Compliant() const { return Pad.Law.Stroke>0.; }
	// Same open branch as FPressureColumn::Project. Neither the
	// effective inverse nor the contact column participates here.
	bool UnloadedAt(double Speed,double H)
	{
		if (Impulse!=0. || Impact>0. || !(Speed-BoundarySpeed>=-Pad.Gap/H)) return false;
		SoftSlope=0.;
		return true;
	}
	double LoadAt(double Rate,double H)
	{
		return Pad.Project(Rate-BoundarySpeed-Impulse*FMath::Max(0.,Effective),
			Effective,H,SoftSlope);
	}
	double MuStatic=0., Mu=0.;
	bool Kinetic=false, Arrival=false, MovingPrimitive=false;
	int32 ContactSlot=INDEX_NONE;
	// The two tangents also share one scalar outside the dense prefix.
	double TangentCross=DBL_MAX;
	FIntPoint Footprint{INDEX_NONE,INDEX_NONE};
	TArray<double> Response;
	TArray<int32,TInlineAllocator<12>> ActiveAxes;
	double Effective = -1.;
	double DotMany(TConstArrayView<double> V) const;
	FORCEINLINE double Dot(TConstArrayView<double> V) const
	{
#if !DO_GUARD_SLOW
		// A scalar bound or a three-coordinate stop is the common row
		// during projection. Keep the sparse general case out of line.
		const auto* const Terms=J.GetData();
		const double* const Values=V.GetData();
		if (J.Num()==1) return Terms[0].Value*Values[Terms[0].Column];
		if (J.Num()==3)
		{
			double Sum=Terms[0].Value*Values[Terms[0].Column];
			Sum+=Terms[1].Value*Values[Terms[1].Column];
			Sum+=Terms[2].Value*Values[Terms[2].Column];
			return Sum;
		}
#endif
		return DotMany(V);
	}
	// SI. A support correction is judged on the motion it can change.
	// Never use the much narrower geometric search band for convergence.
	static constexpr double SupportDrift=1.e-4; // 0.1 mm beyond the material stroke
	static constexpr double RefitDistance=2.e-5; // 0.02 mm in an existing patch
	static double ContactRate(double H) { return FMath::Min(.001,SupportDrift/H); }
	bool LoadedLimit() const { return Category==ECategory::Limit && Impulse!=0. && !J.IsEmpty(); }
	bool NeedsSupportClosure(double Closing,double H) const
	{
		return !Compliant() && Impulse>Impact && !J.IsEmpty() &&
			SupportError(Closing)*H>SupportDrift && (Impulse-Impact)*FMath::Abs(Closing)>1.e-6;
	}
	// Speed-form complementarity residual. An imposed impact is not
	// incremental support, so its rebound speed is free to be positive.
	double SupportError(double Closing) const
	{
		const double Capacity=FMath::Max(0.,Impulse-Impact)*FMath::Max(0.,Effective);
		return FMath::Abs(FMath::Min(Capacity,-Closing));
	}
	double Error(const FState& State,double H,TConstArrayView<double> V) const
	{
		if (Region) return Region->Error(State,H,V);
		if (Envelope)
		{
			const auto& C=*Envelope;
			const double X=State.Q[C.Input]+H*V[C.Input];
			if (!C.Contains(Piece,X))
				return C.Sign()*(C.Value(C.Find(X),X)-(State.Q[C.Output]+H*V[C.Output]))/H;
		}
		if (Compliant()) return Pad.Defect(Dot(V)-BoundarySpeed,Impulse,Effective,H);
		return Target-Dot(V);
	}
	double Resolution(const FModel& Model) const
	{
		if (Region) return FMotionResolution::Region;
		if (Category==ECategory::Lock)
			return LockSpin ? FMotionResolution::Angle : FMotionResolution::Distance;
		if (Category==ECategory::Limit || Category==ECategory::Retained)
		{
			const int Index=Envelope?Envelope->Output:(J.Num()==1?J[0].Column:INDEX_NONE);
			if (Index!=INDEX_NONE && !Model.Axes[Index].Slide) return FMotionResolution::Angle;
		}
		return FMotionResolution::Distance;
	}
	double ClosingRate(const FModel& Model,double H) const
	{
		return Category==ECategory::Contact?ContactRate(H):FMotionResolution::RowRate(H,Resolution(Model));
	}
	void Add(int32 I,double X) { if (X!=0.) J.Add({I,X}); }
};

struct FIslandStats
{
	int32 PeakIslands=0,SmallestIslands=MAX_int32,Changes=0;
	int64 ActivatedAxes=0,UntouchedAxes=0;
	int32 DirectedPeak=0,CyclicPeak=0;
	bool operator==(const FIslandStats&) const = default;
};
/** All matrices and velocities are owned by this single evaluation. No target or controller data enters Step. */
struct FStep : public FIslandStats
{
	TArray<FTransform> World;
	TArray<FTwist> Columns, Velocity, Bias;
	TArray<FTwist> Mapped;
	template<class Operator> void DependentColumns(const FModel& Model,int Node,Operator&& Add) const
	{
		for (int I=Model.Links[Node].Chain;I!=INDEX_NONE;I=Model.Dependent[I].Parent)
		for (const auto& Term:Model.Dependent[I].Terms)
			Add(Term.Index,Mapped[I],Term.Gain);
	}
	template<class Operator> void RelativeColumns(const FModel& Model,int A,int B,Operator&& Add) const
	{
		const auto& Left=Model.Links[A].Path;
		const auto* Right=B>=0?&Model.Links[B].Path:nullptr;
		int Common=0;
		if (Right) while (Common<Left.Num() && Common<Right->Num() && Left[Common]==(*Right)[Common]) ++Common;
		if (Model.Links[A].Chain<0 && (!Right || Model.Links[B].Chain<0))
		{
			for (int I=Common;I<Left.Num();++I) Add(Left[I],Columns[Left[I]],1.);
			if (Right) for (int I=Common;I<Right->Num();++I) Add((*Right)[I],Columns[(*Right)[I]],-1.);
			return;
		}
		// A column in the common rigid ancestry can still drive an
		// independent relative change through a surface transmission.
		struct FTerm { int J; FTwist Motion; bool FromSite=false; };
		TArray<FTerm,TInlineAllocator<16>> Terms;
		auto Sum=[&](int J,const FTwist& X,double Mult)
		{
			for (auto& T:Terms) if (T.J==J) {T.Motion.Add(X,Mult);return;}
			Terms.Add({J,{}});
			Terms.Last().Motion.Add(X,Mult);
		};
		for (int I=Common;I<Left.Num();++I) Sum(Left[I],Columns[Left[I]],1.);
		DependentColumns(Model,A,Sum);
		for (auto& T:Terms) T.FromSite=true;
		if (Right)
		{
			for (int I=Common;I<Right->Num();++I) Sum((*Right)[I],Columns[(*Right)[I]],-1.);
			DependentColumns(Model,B,[&](int J,const FTwist& X,double G){Sum(J,X,-G);});
		}
		for (const auto& T:Terms)
		{
			if (T.FromSite) Add(T.J,T.Motion,1.);
			else
			{
				FTwist Other;
				Other.Add(T.Motion,-1.);
				Add(T.J,Other,-1.);
			}
		}
	}
	TArray<FPoint> Centers;
	TArray<FCentroid> Free;
	void Measure(const FModel& Model,int Tree,FCentroid& Result) const;
	void CaptureCentroids(const FModel& Model,TConstArrayView<FLoad> Loads,double H);
	bool IntegrateCentroids(const FModel& Model,FState& State,const TArray<FRow>& Rows);
	TArray<double> Mass, Net, Diagonal, Predicted;
	TArray<double> LoadImpulse; // applied world loads before eliminating driven columns
	// Finite internal feedback b*(u-v_out), in mechanical coordinates.
	// Store the law, not an outgoing impulse, so a replay has to solve
	// for its effort again with its own contact reactions.
	TArray<FVector2d> RateLaw;
	double CatchGain(int I) const {return RateLaw.IsValidIndex(I)?RateLaw[I].X:0.;}
	double ReactionEffort(int I,double V) const {return RateLaw.IsValidIndex(I)?RateLaw[I].X*(RateLaw[I].Y-V):0.;}
	// Only the owner of the accepted left state can opt into reuse. No
	// material, motor, constraint tangent or external impulse is cached.
	TArray<double> LeftMass;
	// Both backends expose the same inertia action. Retained boundaries
	// use the packed factor with its explicit reaction terms.
	bool HadRateLaw=false;
	enum class EFactorChoice : uint8 { Auto, Packed, Spatial };
	EFactorChoice FactorChoice=EFactorChoice::Auto;
	bool ArticulatedActive=false;
	int64 SpatialFactors=0;
	TArray<FTwist> CompositeColumn,Lift;
	TArray<double> Pivot;
	TArray<int32> Predecessor;
	bool FactorArticulated(const FModel& Model,double H);
	void ArticulatedMobility();
	void ApplyArticulated(TArrayView<double*> Right,TConstArrayView<int32> Subset) const;
	void AppliedInertia(const FModel& Model,TConstArrayView<double> Delta,TArray<double>& Out) const;
	void SolvePanel(const FModel& Model,TArrayView<TArray<double>> Right) const;
	TBitArray<> RebuildBlock;
	double FactoredStep=0.;
	bool FeedbackReady=false;
	int64 Assembled=0,FactorBlocks=0,KeptBlocks=0,ReusedInertia=0;
	// Covers both the mass factor and projected anchor rows. A step-size
	// retry with the same inverse may retain columns, never impulses.
	int64 InverseRevision=0;
	// ValidColumns remains a per-attempt activation mask, also consumed
	// by rank decisions. ColumnRevision controls storage reuse only.
	TArray<int64> ColumnRevision;
	mutable int64 BackSubstitutions=0;
	// Entries of A - diag(A_ff, I). Reuse them both for the imposed
	// acceleration and for recovering the full, signed support reaction.
	struct FBoundaryTerm { int32 I,J; double Value; };
	TArray<FBoundaryTerm> BoundaryTerms;
	TArray<int32> DrivenAxes;
	TBitArray<> Prescribed;
	struct FAnchor
	{
		int32 Row;
		TArray<FEntry,TInlineAllocator<12>> J;
		TArray<double> Direction;
		double Read(TConstArrayView<double> Rates) const
		{
			double Total=0.;
			for (auto E:J) Total+=E.Value*Rates[E.Column];
			return Total;
		}
		void AddTo(TArray<double>& Rates,double D) const
		{
			if (!D) return;
			for (int I=0;I<Direction.Num();++I) Rates[I]+=D*Direction[I];
		}
	};
	TArray<FAnchor> Anchors;
	// Sequential symmetric rank-one updates, prior to bilateral elimination.
	TArray<FAnchor> Elastic;
	TArray<double> ElasticMetric;
	FSheetTangent Sheet;
	TArray<double> SupportedCholesky;
	bool Supported(const FModel& Model,const FState& State,double H,TConstArrayView<FRow> Rows);
	void ApplySupported(TArray<double>& X) const;
	void SupportedBalance(const FModel& Model,const FState& State,const TArray<double>& End,TArray<double>& Out) const;
	void CompileElastic(const FModel& Model,const FState& State,double H);
	void AddElastic(const FModel& Model,TConstArrayView<double> V,TArray<double>& Out) const;
	void CorrectMobility(const FModel& Model);
	void Constrain(const FModel& Model,TConstArrayView<FRow> Rows);
	void PrescribedVelocity(const FModel& Model,const FState& State,TConstArrayView<FRow> Rows,TArray<double>& Rates,bool Instant=false) const;
	TArray<double> ResponseRoot, RowSums, ResponseMass;
	// Lazily touched mass columns. Never form a dense inverse.
	TArray<TArray<double>> LocalColumns;
	TBitArray<> ValidColumns;
	int64 RegionUpdates=0,RegionFallbacks=0,EnvelopeUpdates=0,EnvelopeCorners=0;
	TArray<double> BlockWork,ProjectedTrial;
	// An Advance fixes the linear contact Jacobians and constrained
	// inverse. Only the active loads, velocities and targets change. Keep
	// a bounded panel of actual ordered products; the transposed dot is
	// not interchangeable after rounding. Nonlinear stops never enter it.
	struct FContactProducts { uint64 Ready; double Value[64]; };
	TArray<FContactProducts> Products;
	int64 ProductReuses=0,ReusedPanels=0;
	double Mobility(const FRow& Direction,const FRow& Source)
	{
		if (Direction.ContactSlot<0 || Source.ContactSlot<0) return Direction.Dot(Source.Response);
		auto& Panel=Products.GetData()[Direction.ContactSlot];
		const int32 J=Source.ContactSlot;
		const uint64 Bit=uint64(1)<<J;
		if ((Panel.Ready&Bit)==0)
		{
			Panel.Value[J]=Direction.Dot(Source.Response);
			Panel.Ready|=Bit;
		}
		else ++ProductReuses;
		return Panel.Value[J];
	}
	int64 Tried=0,Polished=0;
	int64 ReducedTrials=0,ReducedSteps=0;
	int64 BlockCalls=0,BlockOverflow=0,BlockDrops=0,NullTrials=0;
	int64 PressureBlocks=0,PressureAccepted=0;
	int64 PressureFronts=0,PressureFrontUpdates=0;
	struct FPressureChange
	{
		double Increase=0.,Previous=0.,Next=0.,Mobility=0.,Target=0.,Time=0.,Step=0.;
		int32 Row=0;
		bool operator==(const FPressureChange&) const = default;
	};
	enum EPressureStage { ViaSeed,ViaScalar,ViaNormal,ViaCondensed,ViaJointBlock,NumStages };
	FPressureChange PressureChanges[NumStages];
	double AtSeconds=0.,Interval=0.;
	void Reaction(EPressureStage Stage,int32 I,const FRow& R,double Pressure)
	{
		if (R.Category!=FRow::ECategory::Contact) return;
		auto& C=PressureChanges[Stage];
		if (Pressure-R.Impulse>C.Increase)
			C={Pressure-R.Impulse,R.Impulse,Pressure,R.Effective,R.Target-R.BoundarySpeed,AtSeconds,Interval,I};
	}
	double PeakAppliedNormal=0.,PeakNewContact=0.;
	int32 PeakBlock=0;
	int64 ContactHigh=0,LimitHigh=0,FrictionHigh=0,LockHigh=0,UnresolvedTiny=0;
	double MaxLimitAtPass=0.,MaxSupportAtPass=0.;
	const TArray<double>& AxisResponse(const FModel& Model,int32 Axis);
	bool EnforceEnvelope(const FModel& Model,const FState& State,double H,FRow& R);
	bool EnforceRegion(const FModel& Model,const FState& State,double H,FRow& R);
	void PrepareFeedback(const FModel& Model);
	double Residual = 0., MomentumError = 0.;
	bool WithinResolution = true;
	int32 Iterations = 0,PeakRows=0;
	int64 Selected=0,Considered=0,CoupledSteps=0,Calls=0,Unresolved=0,StallCorrections=0;
	double CorrectionSeconds=0.,FrictionSeconds=0.,EndStopSeconds=0.;
	double StopCorrectionSeconds=0.,StopShearSeconds=0.;
	double SweepSeconds=0.,StopProjectSeconds=0.,StopFrictionSeconds=0.;
	int64 StopSlides=0;
	int64 NormalSize=0,NormalRank=0;
	struct FConvergence
	{
		int64 Samples=0,Slower=0,Near=0,Plateau=0;
		double Velocity=0.,Duration=0.;
	};
	FConvergence Progress[7];
	int64 StopIterations=0;
	int32 Singular = INDEX_NONE;
	TArray<FIntPoint> Connections,Reads,Consumers;
	TArray<int32> Islands,PreviousIslands,Order;
	TArray<TArray<int32>> Batches;
	void Couple(const FModel& Model,int A,int B);
	void Partition(const FModel& Model,const TArray<FRow>& Rows);

	enum class EKinematics : uint8 { Full, Pose, Unloaded };
	void Kinematics(const FModel& Model, const FState& State,EKinematics Scope=EKinematics::Full,
		TConstArrayView<int32> PoseLinks={});
	static void Drift(const FModel& Model,FState& State,const TArray<double>& Rates,double H);
	using FSurfaceUpdate=TFunctionRef<bool(int32,TConstArrayView<int32>)>;
	bool Factor(const FModel& Model, const FState& State, double H, TConstArrayView<FLoad> Loads,TConstArrayView<FRow> Rows,bool SameLeft=false);
	// Pure inertia at an incoming state. No loads, damping or velocity
	// step. Both centroid and tree assembly index loads by physical body.
	bool FactorInertia(const FModel& Model,const FState& State,TArray<FLoad>& Zero,TConstArrayView<FRow> Rows={})
	{
		Zero.SetNum(Model.Bodies.Num());
		Kinematics(Model,State);
		return Factor(Model,State,0.,Zero,Rows);
	}
	void Solve(const FModel& Model, TArray<double>& X,TConstArrayView<int32> Subset={}) const;
	// Unprojected response of the free block. For impulse accounting and free inertia calibration.
	// Retained channels are prescribed and accounted for in the boundary term.
	void InvertFreeMass(const FModel& Model,TArray<double>& X,TConstArrayView<int32> Subset={}) const;
	int64 ResponseProbes=0,ResponsePasses=0;
	bool Advance(const FModel& Model, FState& State, double H, TConstArrayView<double> Effort,
		TArray<FRow>& Rows, TFunctionRef<bool()> Cancelled,bool SameRows=false,FSurfaceUpdate* Update=nullptr,double Forcing=0.);
	// Four consecutive rows share one ordered union of ancestor indices.
	// These packets contain the actual factored coefficients, before anchor
	// projection. They are independent of the applied right hand side.
	struct FPacket
	{
		int32 Begin,End;
		double Diag[4],A10,A20,A21,A30,A31,A32;
	};
	TArray<FPacket> Packets;
	TArray<int32> PrefixAxes;
	TArray<FVector4d> PrefixRows;
	void PackFactor(const FModel& Model);
	void SubstitutePackets(double* Values) const;
};

namespace Projection
{
	void Activate(const FModel& Model,FStep& Step,FRow& Row);
	void Apply(FRow& R,double Value,TArray<double>& V);
	void TangentImpulse(double A,double B,double C,double Rx,double Ry,double Static,double Dynamic,
		double& U,double& T,bool& Kinetic);
	bool Condense(FStep& Step,TArray<FRow>& Rows,TConstArrayView<int32> Set);
	bool Coupled(FStep& Step,const FState& State,double H,TArray<FRow>& Rows,TConstArrayView<int32> Set);
	bool PressureResponse(FStep& Step,const FState& State,double H,TArray<FRow>& Rows,TConstArrayView<int32> Set);
}

FQuat ExpRotation(const FVector& R);
FVector RotationLog(FQuat Q);
}
