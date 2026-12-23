#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentActiveReactions.h"
#include "Algo/Count.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
FORCENOINLINE double FRow::DotMany(TConstArrayView<double> V) const
{
	double R=0.;
	const FEntry* const Terms=J.GetData();
	const double* const Values=V.GetData();
	// Columns are validated when rows are assembled. Accumulate in
	// insertion order, including any repeated columns.
	int32 I=0;
#if !DO_GUARD_SLOW
	// Schedule independent gathers before consuming the running sum.
	// The ordered sum also handles repeated, unsorted column indices.
	for (;I+4<=J.Num();I+=4)
	{
		const auto* T=Terms+I;
		const double A=T[0].Value*Values[T[0].Column],B=T[1].Value*Values[T[1].Column];
		const double C=T[2].Value*Values[T[2].Column],D=T[3].Value*Values[T[3].Column];
		R+=A; R+=B; R+=C; R+=D;
	}
#endif
	for (;I<J.Num();++I)
	{
		const FEntry& Term=Terms[I];
		checkSlow(uint32(Term.Column)<uint32(V.Num()));
		R+=Term.Value*Values[Term.Column];
	}
	return R;
}

FQuat ExpRotation(const FVector& R)
{
	const double A=R.Size();
	return A<1.e-10 ? FQuat(.5*R.X,.5*R.Y,.5*R.Z,1.).GetNormalized() : FQuat(R/A,A);
}

FVector RotationLog(FQuat Q)
{
	Q.Normalize();
	if (Q.W<0.) Q=Q * -1.;
	const FVector V(Q.X,Q.Y,Q.Z);
	const double S=V.Size();
	return S<1.e-10 ? V*2. : V*(2.*FMath::Atan2(S,Q.W)/S);
}

int32 FModel::AddLink(int32 Parent, const FTransform& Rest)
{
	FLink& L=Links.AddDefaulted_GetRef();
	L.Parent=Parent;
	L.Rest=Rest;
	return Links.Num()-1;
}
int32 FModel::AddAxis(int32 Link, bool Slide, int32 Dimension)
{
	const int32 I=Axes.Add(FAxis{Link,Slide,Dimension});
	Links[Link].Axes.Add(I);
	return I;
}
void FModel::Finalize()
{
	Slots=0;
	FreeTrees.Reset();
	Blocks.Reset();
	for (int I=0;I<Links.Num();++I)
	{
		auto& L=Links[I];
		L.Tangent=L.Rotation==EJointRotation::Orientation &&
			Algo::CountIf(L.Axes,[&](int J){return !Axes[J].Slide;})==3;
		L.Path.Reset();
		if (L.Parent!=INDEX_NONE)
		{
			L.Path=Links[L.Parent].Path;
			L.FreeTree=Links[L.Parent].FreeTree;
		}
		else if (L.Tangent && L.Axes.Num()==6)
		{
			L.FreeTree=FreeTrees.AddDefaulted();
			FreeTrees.Last().Root=I;
		}
		const int Upper=L.Parent>=0?Links[L.Parent].Chain:INDEX_NONE;
		L.Chain=L.Map>=0?L.Map:Upper;
		if (L.Map>=0) Dependent[L.Map].Parent=Upper;
		for (int J:L.Axes)
		{
			Axes[J].Block=L.Path.IsEmpty()?Blocks.AddDefaulted():Axes[L.Path[0]].Block;
			Blocks[Axes[J].Block].Add(J);
			Axes[J].Depth=L.Path.Num();
			Axes[J].Offset=Slots;
			L.Path.Add(J);
			Slots+=L.Path.Num();
		}
	}
	CoupledMass.Reset();
	if (!Dependent.IsEmpty()) for (const auto& Body:Bodies)
		if (Links[Body.Bone].Chain>=0) CoupledMass.AddUnique(Body.Bone);
	if (!Elements.IsEmpty() || !Sheets.IsEmpty())
	{
		// A passive transmission can connect otherwise disjoint roots.
		TArray<int> Root;
		for (int I=0;I<Blocks.Num();++I) Root.Add(I);
		auto Find=[&](int I)
		{
			while (Root[I]!=I) I=Root[I]=Root[Root[I]];
			return I;
		};
		for (const auto& E:Elements)
		{
			int A=INDEX_NONE;
			for (const auto& G:E.Gears)
			{
				int B=Find(Axes[G.Coordinate].Block);
				if (A==INDEX_NONE) A=B;
				else if (A!=B) {Root[FMath::Max(A,B)]=FMath::Min(A,B);A=FMath::Min(A,B);}
			}
		}
		for (const auto& S:Sheets)
		{
			auto Join=[&](int I,int J)
			{
				const auto& X=Links[I].Path;
				const auto& Y=Links[J].Path;
				if (X.IsEmpty() || Y.IsEmpty()) return;
				const int A=Find(Axes[X[0]].Block),B=Find(Axes[Y[0]].Block);
				if (A!=B) Root[FMath::Max(A,B)]=FMath::Min(A,B);
			};
			for (const auto& E:S.Edges) Join(E.A,E.B);
			for (const auto& P:S.Pins) for (const auto& W:P.Support)
			{
				Join(P.Node,W.Link);
				for (int I=Links[W.Link].Chain;I>=0;I=Dependent[I].Parent)
				for (const auto& Term:Dependent[I].Terms) Join(P.Node,Axes[Term.Index].Node);
			}
		}
		Blocks.Reset();
		TArray<int> Group;
		Group.Init(INDEX_NONE,Root.Num());
		for (int I=0;I<Axes.Num();++I)
		{
			int& B=Group[Find(Axes[I].Block)];
			if (B<0) B=Blocks.AddDefaulted();
			Axes[I].Block=B;
			Blocks[B].Add(I);
		}
	}
	for (int I=0;I<Bodies.Num();++I)
	{
		const int Tree=Links[Bodies[I].Bone].FreeTree;
		if (Tree!=INDEX_NONE) FreeTrees[Tree].Parts.Add(I);
	}
}

namespace Spatial
{
inline FVector Unit(int32 I) { return I==0 ? FVector::XAxisVector : I==1 ? FVector::YAxisVector : FVector::ZAxisVector; }
inline double Pair(const FTwist& A,const FTwist& B)
{
	return (A.Linear|B.Linear)+(A.Angular|B.Angular);
}
inline FVector RotateInertia(const FTensor& I,const FQuat& R,const FVector& W)
{
	return R.RotateVector(I.Apply(R.UnrotateVector(W)));
}

// Left Jacobian of exp(r) and its material derivative. Hinge axes are constant in the parent frame.
struct FExponential
{
	FVector R, D;
	double A=0., B=0., DA=0., DB=0.;
	FExponential(const FVector& InR,const FVector& InD) : R(InR),D(InD)
	{
		const double U=R.SizeSquared(), Product=R|D;
		if (U<1.e-6)
		{
			A=.5-U/24.+U*U/720.;
			B=1./6.-U/120.+U*U/5040.;
			DA=Product*(-1./12.+U/180.);
			DB=Product*(-1./60.+U/1260.);
		}
		else
		{
			const double T=FMath::Sqrt(U), S=FMath::Sin(T)/T;
			A=(1.-FMath::Cos(T))/U;
			B=(1.-S)/U;
			DA=(S-2.*A)*Product/U;
			DB=(A-3.*B)*Product/U;
		}
	}
	FVector Apply(const FVector& X) const { const FVector V=R^X; return X+V*A+(R^V)*B; }
	FVector Rate(const FVector& X) const
	{
		const FVector V=R^X, W=D^X;
		return V*DA+W*A+(R^V)*DB+((D^V)+(R^W))*B;
	}
};
}

void FStep::Drift(const FModel& Model,FState& State,const TArray<double>& Rates,double H)
{
	// Unconstrained three-axis orientation uses a spatial tangent velocity. Compose
	// a unit rotation, never integrate a rotation vector through its pi branch.
	for (const auto& Link:Model.Links)
	{
		if (!Link.Tangent)
		{
			for (int I:Link.Axes) State.Q[I]+=H*Rates[I];
			continue;
		}
		FVector R(0.),W(0.);
		for (int I:Link.Axes)
		{
			const auto& A=Model.Axes[I];
			if (A.Slide) { State.Q[I]+=H*Rates[I]; continue; }
			R[A.Dimension]=State.Q[I];
			W[A.Dimension]=Rates[I];
		}
		const FVector Next=RotationLog((ExpRotation(W*H)*ExpRotation(R)).GetNormalized());
		for (int I:Link.Axes)
			if (!Model.Axes[I].Slide) State.Q[I]=Next[Model.Axes[I].Dimension];
	}
}
void FStep::Kinematics(const FModel& Model,const FState& State,EKinematics Scope,TConstArrayView<int32> PoseLinks)
{
	using namespace Spatial;
	const bool PoseOnly=Scope==EKinematics::Pose, Unloaded=Scope==EKinematics::Unloaded;
	if (Unloaded && !Free.ContainsByPredicate([](const FCentroid& F){return F.Unloaded();})) return;
	const auto InScope=[&](const FLink& L)
	{
		return !Unloaded || (L.FreeTree>=0 && Free[L.FreeTree].Unloaded());
	};
	World.SetNum(Model.Links.Num());
	if (!PoseOnly)
	{
		Columns.SetNum(Model.Axes.Num());
		Mapped.SetNum(Model.Dependent.Num());
		Velocity.SetNum(Model.Links.Num());
		Bias.SetNum(Model.Links.Num());
	}
	// Pose sampling uses an ancestor-closed list. The momentum update
	// affects only complete, unloaded free trees. Every link in each
	// tree inherits its root's index, including links without mass.
	const bool Partial=PoseOnly && !PoseLinks.IsEmpty();
	const int32 Count=Partial?PoseLinks.Num():Model.Links.Num();
	for (int32 K=0; K<Count; ++K)
	{
		const int32 B=Partial?PoseLinks[K]:K;
		const FLink& L=Model.Links[B];
		if (!InScope(L)) continue;
		const FTransform Parent=L.Parent<0 ? FTransform::Identity : World[L.Parent];
		const FQuat LocalBasis=L.Rest.GetRotation()*L.Basis;
		FVector R=L.FixedTurn, D(0.), Slide=L.FixedSlide, ShiftRate(0.);
		for (const int32 I:L.Axes)
		{
			const auto& Axis=Model.Axes[I];
			(Axis.Slide ? Slide : R)[Axis.Dimension]=State.Q[I];
			if (!PoseOnly) (Axis.Slide ? ShiftRate : D)[Axis.Dimension]=State.V[I];
		}
		if (L.Map>=0)
		{
			const auto& M=Model.Dependent[L.Map];
			if (M.Slide>=0)
			{
				Slide[M.Slide]=M.Value(State.Q);
				if (!PoseOnly) ShiftRate[M.Slide]=M.Rate(State.V);
			}
			else
			{
				R.X=M.Value(State.Q);
				if (!PoseOnly) D.X=M.Rate(State.V);
			}
		}
		const bool Ball=L.Rotation==EJointRotation::Ball;
		const double Twist=R.X;
		if (Ball) { R.X=0.; D.X=0.; }
		const FQuat Swing=ExpRotation(R);
		const FQuat Delta=Ball ? Swing*FQuat(FVector::XAxisVector,Twist) : Swing;
		const FTransform Local((LocalBasis*Delta*L.Basis.Inverse()).GetNormalized(),
			L.Rest.GetTranslation()+LocalBasis.RotateVector(Slide),L.Rest.GetScale3D());
		World[B]=Local*Parent;
		if (PoseOnly) continue;
		const FTwist Prev=L.Parent<0 ? L.Velocity : Velocity[L.Parent];
		auto& Vel=Velocity[B];
		auto& Acc=Bias[B];
		Vel=Prev;
		Acc=L.Parent<0 ? FTwist{} : Bias[L.Parent];
		const FQuat Frame=Parent.GetRotation()*LocalBasis;
		const FExponential Chart(R,D);
		const FVector P=World[B].GetTranslation();
		const FVector JointRate=Prev.At(P)+Parent.TransformVector(LocalBasis.RotateVector(ShiftRate));
		for (const int32 I : L.Axes)
		{
			const auto& Axis=Model.Axes[I];
			auto& S=Columns[I];
			FTwist Derivative;
			const FVector E=Unit(Axis.Dimension);
			if (Axis.Slide)
			{
				S={Parent.TransformVector(LocalBasis.RotateVector(E)),FVector::ZeroVector};
				Derivative.Linear=Prev.Angular^S.Linear;
			}
			else
			{
				const bool Twisting=Ball && !Axis.Dimension;
				const FVector UnitLocal=L.Tangent ? E : Twisting ? Swing.RotateVector(E) : Chart.Apply(E);
				const FVector Change=L.Tangent ? FVector::ZeroVector : Twisting ? (Chart.Apply(D)^UnitLocal) : Chart.Rate(E);
				S.Angular=Frame.RotateVector(UnitLocal);
				S.Linear=P^S.Angular;
				Derivative.Angular=(Prev.Angular^S.Angular)+Frame.RotateVector(Change);
				Derivative.Linear=(JointRate^S.Angular)+(P^Derivative.Angular);
			}
			Vel.Add(S,State.V[I]);
			Acc.Add(Derivative,State.V[I]);
		}
		if (L.Map>=0)
		{
			const auto& M=Model.Dependent[L.Map];
			const auto UnitWorld=M.Slide>=0?Parent.TransformVector(LocalBasis.RotateVector(Unit(M.Slide))):Frame.GetAxisX();
			FTwist& S=Mapped[L.Map];
			S=M.Slide>=0 ? FTwist{UnitWorld,FVector::ZeroVector} : FTwist{P^UnitWorld,UnitWorld};
			FTwist Derivative;
			Derivative.Angular=Prev.Angular^S.Angular;
			Derivative.Linear=M.Slide>=0 ? Prev.Angular^UnitWorld : (JointRate^UnitWorld)+(P^Derivative.Angular);
			Vel.Add(S,M.Rate(State.V));
			Acc.Add(Derivative,M.Rate(State.V));
		}
	}
	if (PoseOnly) return;
	Centers.SetNum(Model.Bodies.Num());
	for (int32 I=0; I<Model.Bodies.Num(); ++I)
	{
		const auto& Body=Model.Bodies[I];
		if (!InScope(Model.Links[Body.Bone])) continue;
		auto& C=Centers[I];
		C.Basis=World[Body.Bone].GetRotation();
		C.P=World[Body.Bone].TransformPosition(Body.Center);
		C.V=Velocity[Body.Bone].At(C.P);
	}
}

namespace Spatial
{
struct FComposite
{
	double Mass=0.;
	FVector First=FVector::ZeroVector;
	FVector I[3]={FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
	FTwist RHS;
	FTwist Applied;
	FTwist Apply(const FTwist& S) const
	{
		return {S.Linear*Mass+(S.Angular^First),
			(First^S.Linear)+I[0]*S.Angular.X+I[1]*S.Angular.Y+I[2]*S.Angular.Z};
	}
	void Accumulate(const FComposite& C)
	{
		Mass+=C.Mass;
		First+=C.First;
		for (int K=0; K<3; ++K) I[K]+=C.I[K];
		RHS.Add(C.RHS,1.);
	}
};
}


// Free trees are integrated in centre-of-mass coordinates. Internal torques may
// turn the root, but cannot accelerate the centroid. The six unconstrained base
// velocities are reconstructed from spatial momentum, never from a target.
void FStep::Measure(const FModel& Model,int Tree,FCentroid& Result) const
{
	Result={};
	for (int B:Model.FreeTrees[Tree].Parts)
	{
		const auto& Body=Model.Bodies[B];
		const auto& C=Centers[B];
		Result.Mass+=Body.Mass;
		Result.Center+=C.P*Body.Mass;
		Result.Linear+=C.V*Body.Mass;
		Result.Angular+=(C.P^(C.V*Body.Mass))+
			Spatial::RotateInertia(Body.Inertia,C.Basis,Velocity[Body.Bone].Angular);
	}
	if (Result.Mass>0.) Result.Center/=Result.Mass;
}
void FStep::CaptureCentroids(const FModel& Model,TConstArrayView<FLoad> Loads,double H)
{
	using namespace Spatial;
	Free.Reset(Model.FreeTrees.Num());
	for (const FFreeTree& T:Model.FreeTrees)
	{
		auto& Goal=Free.AddDefaulted_GetRef();
		for (int I:T.Parts)
		{
			const FBody& Body=Model.Bodies[I];
			const FPoint& P=Centers[I];
			const auto& Load=Loads[I];
			const FVector Momentum=Body.Mass*P.V+H*Load.Force+Load.Impulse;
			Goal.Mass+=Body.Mass;
			Goal.Center+=P.P*Body.Mass;
			Goal.Linear+=Momentum;
			Goal.Angular+=(P.P^Momentum)+RotateInertia(Body.Inertia,P.Basis,Velocity[Body.Bone].Angular)+H*Load.Moment+Load.Spin;
		}
		if (Goal.Mass>0.) Goal.Center=(Goal.Center+H*Goal.Linear)/Goal.Mass;
	}
}

bool FStep::IntegrateCentroids(const FModel& Model,FState& State,const TArray<FRow>& Rows)
{
	if (Free.IsEmpty()) return true;
	// A supported sheet transfers momentum through pin rows in the
	// implicit mass, outside the rigid centroid's control volume.
	for (const auto& S:Model.Sheets) for (const auto& P:S.Pins)
		for (const auto& W:P.Support)
		{
			const int Tree=Model.Links[W.Link].FreeTree;
			if (Tree>=0) Free[Tree].Boundary=true;
		}
	using namespace Spatial;
	for (const FRow& Row:Rows)
	{
		if (!Row.Bilateral && FMath::Abs(Row.Impulse)<=1.e-16) continue;
		for (auto E:Row.J)
		{
			const auto& Axis=Model.Axes[E.Column];
			const auto& L=Model.Links[Axis.Node];
			if (L.Parent<0 && L.FreeTree>=0 && FMath::Abs(E.Value)>1.e-14)
				Free[L.FreeTree].Boundary=true;
		}
	}
	Kinematics(Model,State,EKinematics::Unloaded);
	for (int I=0;I<Free.Num();++I)
	{
		const auto& Goal=Free[I];
		if (!Goal.Unloaded()) continue;
		const auto& T=Model.FreeTrees[I];
		const auto& Root=Model.Links[T.Root];
		FVector Center(0.),Linear(0.);
		for (int B:T.Parts)
		{
			Center+=Model.Bodies[B].Mass*Centers[B].P;
			Linear+=Model.Bodies[B].Mass*Centers[B].V;
		}
		Center/=Goal.Mass;
		FVector Angular(0.);
		FVector Inertia[3]={FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
		for (int B:T.Parts)
		{
			const auto& Body=Model.Bodies[B];
			const auto& C=Centers[B];
			const FVector X=C.P-Center;
			Angular+=(X^(Body.Mass*C.V))+RotateInertia(Body.Inertia,C.Basis,Velocity[Body.Bone].Angular);
			for (int J=0;J<3;++J)
			{
				const FVector E=Unit(J);
				Inertia[J]+=RotateInertia(Body.Inertia,C.Basis,E)+Body.Mass*(X^(E^X));
			}
		}
		const FVector Moment=Goal.Angular-(Goal.Center^Goal.Linear)-Angular;
		const FVector YZ=Inertia[1]^Inertia[2];
		const double Det=Inertia[0]|YZ;
		if (!(Det>0.)) return false;
		const FVector DW=FVector(YZ|Moment,(Inertia[2]^Inertia[0])|Moment,(Inertia[0]^Inertia[1])|Moment)/Det;
		const FVector DV=(Goal.Linear-Linear)/Goal.Mass+(DW^(World[T.Root].GetTranslation()-Center));
		const FQuat Base=Root.Rest.GetRotation()*Root.Basis;
		const FVector Shift=Base.UnrotateVector(Goal.Center-Center);
		const FVector Move=Base.UnrotateVector(DV),Turn=Base.UnrotateVector(DW);
		if (Shift.ContainsNaN() || Move.ContainsNaN() || Turn.ContainsNaN()) return false;
		for (int J:Root.Axes)
		{
			const auto& A=Model.Axes[J];
			if (A.Slide) State.Q[J]+=Shift[A.Dimension];
			State.V[J]+=A.Slide ? Move[A.Dimension] : Turn[A.Dimension];
		}
	}
	return true;
}

bool FStep::Factor(const FModel& Model,const FState& State,double H,TConstArrayView<FLoad> Loads,TConstArrayView<FRow> Rows,bool SameLeft)
{
	using namespace Spatial;
	Products.Reset();
	const int32 N=Model.Axes.Num();
	const bool Retained=Rows.ContainsByPredicate([](const FRow& R){return R.Category==FRow::ECategory::Retained;});
	const bool UseSpatial=!Retained && Model.CoupledMass.IsEmpty() && N>0 && (FactorChoice==EFactorChoice::Spatial ||
		(FactorChoice==EFactorChoice::Auto && int64(Model.Slots)>int64(16)*N));
	const bool Reuse=SameLeft && SupportedCholesky.IsEmpty() && UseSpatial==ArticulatedActive && FactoredStep>0. &&
		(UseSpatial?CompositeColumn.Num()==N:LeftMass.Num()==Model.Slots);
	ArticulatedActive=UseSpatial;
	SupportedCholesky.Reset();
	const bool StableMask=Reuse && DrivenAxes.IsEmpty() && !Retained;
	RebuildBlock.Init(!StableMask,Model.Blocks.Num());
	if (StableMask && (FactoredStep!=H || !RateLaw.IsEmpty() || HadRateLaw))
		for (const auto& A:Model.Axes)
			if (!RateLaw.IsEmpty() || HadRateLaw || A.K!=0. || A.D!=0.) RebuildBlock[A.Block]=true;
	const int32 Changed=RebuildBlock.CountSetBits();
	HadRateLaw=!RateLaw.IsEmpty();
	FactorBlocks+=Changed;
	KeptBlocks+=Model.Blocks.Num()-Changed;
	ReusedInertia+=Reuse;
	Assembled+=!Reuse;
	FeedbackReady=FeedbackReady && Changed==0;
	if (UseSpatial) CompositeColumn.SetNumUninitialized(N);
	else if (!Reuse) LeftMass.SetNumUninitialized(Model.Slots);
	LocalColumns.SetNum(N);
	ValidColumns.Init(false,N);
	ColumnRevision.SetNumZeroed(N);
	if (Changed || !Reuse) ++InverseRevision;
	TArray<FComposite> Tree;
	Tree.SetNum(Model.Links.Num());
	Singular=INDEX_NONE;
	CaptureCentroids(Model,Loads,H);
	Mass.SetNumUninitialized(UseSpatial?0:Model.Slots);
	Net.SetNumUninitialized(N);
	LoadImpulse.SetNumUninitialized(N);
	Diagonal.SetNumUninitialized(N);
	for (int32 I=0; I<Model.Bodies.Num(); ++I)
	{
		const auto& Body=Model.Bodies[I];
		const int B=Body.Bone;
		const auto& C=Centers[I];
		const auto& Load=Loads[I];
		auto& Link=Tree[B];
		const FVector W=Velocity[B].Angular;
		const FVector A=Bias[B].At(C.P)+(W^C.V);
		const FVector Spin=RotateInertia(Body.Inertia,C.Basis,Bias[B].Angular)
			+(W^RotateInertia(Body.Inertia,C.Basis,W));
		const FVector Delta=(Load.Force-Body.Mass*A)*H+Load.Impulse;
		Link.RHS.Linear+=Delta;
		Link.RHS.Angular+=(Load.Moment-Spin)*H+Load.Spin+(C.P^Delta);
		const FVector External=Load.Force*H+Load.Impulse;
		Link.Applied.Linear+=External;
		Link.Applied.Angular+=Load.Moment*H+Load.Spin+(C.P^External);
		if (Reuse) continue;
		Link.Mass+=Body.Mass;
		Link.First+=C.P*Body.Mass;
		for (int K=0; K<3; ++K)
		{
			const FVector E=Unit(K);
			Link.I[K]+=RotateInertia(Body.Inertia,C.Basis,E)+Body.Mass*(C.P^(E^C.P));
		}
	}
	TArray<FComposite,TInlineAllocator<4>> MovedMass;
	MovedMass.Reserve(Model.CoupledMass.Num());
	for (int B:Model.CoupledMass) MovedMass.Add(Tree[B]);
	// Composite rigid body algorithm. Only ancestor entries of the lower triangle are live.
	for (int B=Model.Links.Num()-1; B>=0; --B)
	{
		const auto& L=Model.Links[B];
		const auto& C=Tree[B];
		for (int I : L.Axes)
		{
			const auto& Axis=Model.Axes[I];
			if (!Reuse)
			{
				const FTwist P=C.Apply(Columns[I]);
				if (UseSpatial) CompositeColumn[I]=P;
				else for (int J:L.Path)
				{
					if (J>I) break;
					LeftMass[Axis.Offset+Model.Axes[J].Depth]=Pair(P,Columns[J]);
				}
				if (UseSpatial) Diagonal[I]=Pair(P,Columns[I]);
			}
			Net[I]=Pair(C.RHS,Columns[I])+H*(Axis.K*(Axis.Rest-State.Q[I])-(Axis.D+H*Axis.K)*State.V[I]);
			LoadImpulse[I]=Pair(C.Applied,Columns[I]);
			if (!RateLaw.IsEmpty())
			{
				const double Feedback=H*ReactionEffort(I,State.V[I]);
				Net[I]+=Feedback;
				LoadImpulse[I]+=Feedback;
			}
		}
		if (L.Parent>=0)
		{
			Tree[L.Parent].Applied.Add(C.Applied,1.);
			if (Reuse) Tree[L.Parent].RHS.Add(C.RHS,1.);
			else Tree[L.Parent].Accumulate(C);
		}
	}
	// A dependent body has the actual Jacobian J+E. The rigid tree already
	// contributed J'IJ at the current pose. Pull back just the missing
	// E'IJ + J'IE + E'IE. Use direct body composites, never descendants
	// again, including for nested or repeated terms on one driver.
	for (int K=0;K<Model.CoupledMass.Num();++K)
	{
		const int B=Model.CoupledMass[K];
		const auto& Direct=MovedMass[K];
		const auto& Path=Model.Links[B].Path;
		struct FEffect { int Axis; FTwist Value; };
		TArray<FEffect,TInlineAllocator<4>> Extra;
		DependentColumns(Model,B,[&](int J,const FTwist& E,double Gain)
		{
			for (auto& Term:Extra) if (Term.Axis==J) { Term.Value.Add(E,Gain);return; }
			Extra.Add({J,{}}); Extra.Last().Value.Add(E,Gain);
		});
		for (const auto& Term:Extra)
		{
			const int I=Term.Axis;
			Net[I]+=Pair(Direct.RHS,Term.Value);
			LoadImpulse[I]+=Pair(Direct.Applied,Term.Value);
			if (Reuse) continue;
			const FTwist X=Direct.Apply(Term.Value);
			auto Accumulate=[&](int J,double Delta)
			{
				const auto& Row=Model.Axes[FMath::Max(I,J)];
				LeftMass[Row.Offset+Model.Axes[FMath::Min(I,J)].Depth]+=Delta;
			};
			for (int J:Path) Accumulate(J,Pair(X,Columns[J])*(J==I?2.:1.));
			for (const auto& Second:Extra) if (Second.Axis<=I) Accumulate(Second.Axis,Pair(X,Second.Value));
		}
	}
	if (!UseSpatial)
	for (int I=0;I<N;++I)
	{
		const auto& Axis=Model.Axes[I];
		if (!Reuse) Diagonal[I]=LeftMass[Axis.Offset+Axis.Depth];
		if (!RebuildBlock[Axis.Block]) continue;
		FMemory::Memcpy(Mass.GetData()+Axis.Offset,LeftMass.GetData()+Axis.Offset,(Axis.Depth+1)*sizeof(double));
		Mass[Axis.Offset+Axis.Depth]+=H*(Axis.D+CatchGain(I)+H*Axis.K);
	}
	if (UseSpatial)
	{
		DrivenAxes.Reset();
		BoundaryTerms.Reset();
		Prescribed.Init(false,N);
		if (Changed || !Reuse)
		{
			if (!FactorArticulated(Model,H)) return Supported(Model,State,H,Rows);
			++SpatialFactors;
		}
		FactoredStep=H;
		CompileElastic(Model,State,H);
		Constrain(Model,Rows);
		return true;
	}
	// A native component is a prescribed coordinate, not another row for
	// the iterative contact solver. Keep all mass couplings to its motion.
	DrivenAxes.Reset();
	BoundaryTerms.Reset();
	Prescribed.Init(false,N);
	for (const FRow& R:Rows) if (R.Category==FRow::ECategory::Retained)
	{
		const int J=R.J[0].Column;
		if (!Prescribed[J]) { Prescribed[J]=true; DrivenAxes.Add(J); }
	}
	if (DrivenAxes.Num())
		for (int I=0;I<N;++I)
		{
			const auto& A=Model.Axes[I];
			const auto& Path=Model.Links[A.Node].Path;
			const bool Held=Prescribed[I];
			for (int K=0;K<=A.Depth;++K)
			{
				const int J=Path[K];
				if (!Held && !Prescribed[J]) continue;
				auto& Value=Mass[A.Offset+K];
				const double Replace=I==J?1.:0.;
				if (Value!=Replace) BoundaryTerms.Add({I,J,Value-Replace});
				Value=Replace;
			}
		}
	// Eliminate leaves first. A tree produces no fill outside each link's ancestor path.
	for (int I=N-1; I>=0; --I)
	{
		if (!RebuildBlock[Model.Axes[I].Block]) continue;
		const double MassPivot=Mass[Model.Axes[I].Offset+Model.Axes[I].Depth];
		if (!(MassPivot>0.) || !FMath::IsFinite(MassPivot))
		{
			Singular=I;
			return Supported(Model,State,H,Rows);
		}
		const auto& Path=Model.Links[Model.Axes[I].Node].Path;
		for (int Pos=Path.Num()-1; Pos>=0; --Pos)
		{
			const int J=Path[Pos];
			if (J>=I) continue;
			const double F=Mass[Model.Axes[I].Offset+Model.Axes[J].Depth]/MassPivot;
			for (int K=0; K<=Pos; ++K) Mass[Model.Axes[J].Offset+K]-=F*Mass[Model.Axes[I].Offset+K];
			Mass[Model.Axes[I].Offset+Model.Axes[J].Depth]=F;
		}
	}
	if (Changed || !Reuse) PackFactor(Model);
	FactoredStep=H;
	CompileElastic(Model,State,H);
	Constrain(Model,Rows);
	return true;
}

// A shared mechanical element contributes h(d+h k) g g^T. Each
// update uses the already corrected inverse and its transpose. Rebuild
// only on new left states or new step sizes, never on motor corrections.
void FStep::CompileElastic(const FModel& Model,const FState& State,double H)
{
	if (Model.Elements.IsEmpty() && Elastic.IsEmpty() && Model.Sheets.IsEmpty() && Sheet.Terms.IsEmpty()) return;
	Sheet.Terms.Reset();Sheet.Valid=true;Sheet.Converged=true;
	Elastic.Reset();ElasticMetric.Reset();
	Anchors.Reset();
	FeedbackReady=false;
	++InverseRevision;
	if (H<=0.) return;
	for (const auto& E:Model.Elements)
	{
		const double C=H*(E.D+H*E.K);
		if (!(C>0.)) continue;
		TArray<double> Z;
		Z.Init(0.,Model.Axes.Num());
		double Q=0.,V=0.;
		for (const auto& G:E.Gears)
		{
			const int I=G.Coordinate;
			Q+=G.Ratio*State.Q[I];
			V+=G.Ratio*State.V[I];
			Z[I]+=G.Ratio;
		}
		for (const auto& G:E.Gears)
		{
			const int I=G.Coordinate;
			Net[I]+=G.Ratio*(H*E.K*(E.Rest-Q)-C*V);
			if (!DrivenAxes.IsEmpty())
				for (const auto& Other:E.Gears)
					if (Other.Coordinate<=I && (Prescribed[I] || Prescribed[Other.Coordinate]))
						BoundaryTerms.Add({I,Other.Coordinate,C*G.Ratio*Other.Ratio});
		}
		Solve(Model,Z);
		double Denominator=1.;
		for (const auto& G:E.Gears) Denominator+=C*G.Ratio*Z[G.Coordinate];
		ElasticMetric.Add(Denominator/C);
		auto& A=Elastic.AddDefaulted_GetRef();
		for (const auto& G:E.Gears) A.J.Add({G.Coordinate,G.Ratio});
		for (double& X:Z) X*=C/Denominator;
		A.Direction=MoveTemp(Z);
	}
	if (!Model.Sheets.IsEmpty()) Sheet.Build(Model,State,*this,H);
}
void FStep::AddElastic(const FModel& Model,TConstArrayView<double> V,TArray<double>& Out) const
{
	Sheet.Multiply(V,Out);
	for (const auto& E:Model.Elements)
	{
		double Delta=0.;
		for (const auto& G:E.Gears) if (!Prescribed[G.Coordinate]) Delta+=G.Ratio*V[G.Coordinate];
		Delta*=FactoredStep*(E.D+FactoredStep*E.K);
		for (const auto& G:E.Gears) if (!Prescribed[G.Coordinate]) Out[G.Coordinate]+=G.Ratio*Delta;
	}
}
void FStep::CorrectMobility(const FModel& Model)
{
	if (Elastic.IsEmpty()) return;
	for (int I=0;I<Model.Axes.Num();++I) if (!Prescribed[I])
	{
		double Mobility=1./ResponseMass[I];
		for (int K=0;K<Elastic.Num();++K)
			Mobility-=ElasticMetric[K]*FMath::Square(Elastic[K].Direction[I]);
		if (Mobility>0.) ResponseMass[I]=1./Mobility;
	}
}

// Orthogonalize the relative anchor rows in the inverse mass metric.
// Direction[i] is dual to row i and annihilates all preceding rows.
// Dependent rows introduce no new impulse direction. Their actual
// position/orientation error is still measured by the nonlinear solve.
void FStep::Constrain(const FModel& Model,TConstArrayView<FRow> Rows)
{
	if (Anchors.IsEmpty() && !Rows.ContainsByPredicate([](const auto& R)
		{ return R.Category==FRow::ECategory::Lock && !R.J.IsEmpty(); })) return;
	Anchors.Reset();
	ValidColumns.Init(false,Model.Axes.Num());
	++InverseRevision;
	// Rank-revealing pivoting in the kinetic metric. A relative lock on
	// one hinge yields three world rows. The first may be only roundoff:
	// normalizing it would amplify a sub-ulp quaternion error into motion.
	// Keep the original rows for end verification and impulse recovery.
	struct FPivot
	{
		int Row;
		double Reference=0.;
		TArray<double> Direction;
	};
	TArray<FPivot,TInlineAllocator<6>> Remaining;
	for (int I=0;I<Rows.Num();++I)
	{
		const auto& R=Rows[I];
		if (R.Category!=FRow::ECategory::Lock || R.J.IsEmpty()) continue;
		auto& P=Remaining.AddDefaulted_GetRef();
		P.Row=I;
		P.Direction.Init(0.,Model.Axes.Num());
		for (auto E:R.J)
		{
			P.Direction[E.Column]+=E.Value;
			if (!Prescribed[E.Column] && Diagonal[E.Column]>0.)
				P.Reference+=FMath::Square(E.Value)/Diagonal[E.Column];
		}
		Solve(Model,P.Direction);
	}
	while (!Remaining.IsEmpty())
	{
		double Peak=0.;
		int Pick=INDEX_NONE;
		for (int I=0;I<Remaining.Num();++I)
		{
			auto& P=Remaining[I];
			const double D=Rows[P.Row].Dot(P.Direction);
			if (D>Peak && D>1.e-13*P.Reference) {Pick=I;Peak=D;}
		}
		if (Pick<0) break;
		auto& P=Remaining[Pick];
		// Reorthogonalize the winner before its reciprocal is formed.
		for (const auto& A:Anchors) A.AddTo(P.Direction,-A.Read(P.Direction));
		const auto& R=Rows[P.Row];
		const double D=R.Dot(P.Direction);
		if (D>1.e-13*P.Reference)
		{
			auto& A=Anchors.AddDefaulted_GetRef();
			A.Row=P.Row;
			A.J=R.J;
			for (double& X:P.Direction) X/=D;
			A.Direction=MoveTemp(P.Direction);
			for (auto& Other:Remaining) if (Other.Row!=P.Row)
				A.AddTo(Other.Direction,-A.Read(Other.Direction));
		}
		Remaining.RemoveAt(Pick,1,EAllowShrinking::No);
	}
}

// For M = L^T D L (leaf-first), store R = L^-1 D^-1/2 on the
// ancestor pattern. R R^T is the inverse of the factored joint response.
// The infinity norm of |R|^T diag(h^2 k + 2h d) |R| bounds the explicit
// feedback modes for collocated PD. For directed observations or geared
// actuation this is a local step-size estimate, not a feasibility test.
void FStep::PrepareFeedback(const FModel& Model)
{
	if (FeedbackReady) return;
	FeedbackReady=true;
	const int N=Model.Axes.Num();
	ResponseMass.SetNumUninitialized(N);
	if (!SupportedCholesky.IsEmpty())
	{
		TArray<double> X;
		for (int I=0;I<N;++I)
		{
			X.Init(0.,N);X[I]=1.;
			Solve(Model,X);
			ResponseMass[I]=X[I]>1.e-15?1./X[I]:Diagonal[I];
		}
		return;
	}
	if (ArticulatedActive)
	{
		ArticulatedMobility();
		CorrectMobility(Model);
		return;
	}
	ResponseRoot.SetNumUninitialized(Model.Slots);
	for (int I=0;I<N;++I)
	{
		const auto& A=Model.Axes[I];
		auto* R=ResponseRoot.GetData()+A.Offset;
		const auto& Path=Model.Links[A.Node].Path;
		for (int K=0;K<A.Depth;++K) R[K]=0.;
		if (Prescribed[I])
		{
			R[A.Depth]=0.;
			ResponseMass[I]=Diagonal[I];
			continue;
		}
		R[A.Depth]=1./FMath::Sqrt(Mass[A.Offset+A.Depth]);
		for (int K=0;K<A.Depth;++K)
		{
			const double F=Mass[A.Offset+K];
			if (F==0.) continue;
			const auto* Parent=ResponseRoot.GetData()+Model.Axes[Path[K]].Offset;
			for (int J=0;J<=K;++J) R[J]-=F*Parent[J];
		}
		double Mobility=0.;
		for (int K=0;K<=A.Depth;++K) Mobility+=R[K]*R[K];
		ResponseMass[I]=1./Mobility;
	}
	CorrectMobility(Model);
}

void FStep::Solve(const FModel& Model,TArray<double>& X,TConstArrayView<int32> Subset) const
{
	++BackSubstitutions;
	InvertFreeMass(Model,X,Subset);
	for (const auto& E:Elastic) E.AddTo(X,-E.Read(X));
	if (!Sheet.Terms.IsEmpty()) Sheet.Invert(Model,*this,X);
	for (const auto& A:Anchors) A.AddTo(X,-A.Read(X));
}
void FStep::InvertFreeMass(const FModel& Model,TArray<double>& X,TConstArrayView<int32> Subset) const
{
	if (!SupportedCholesky.IsEmpty()) { ApplySupported(X);return; }
	const int N=Subset.IsEmpty()?X.Num():Subset.Num();
	double* V=X.GetData();
	if (ArticulatedActive)
	{
		ApplyArticulated(MakeArrayView(&V,1),Subset);
		return;
	}
	for (int I:DrivenAxes) V[I]=0.;
	const auto* Axes=Model.Axes.GetData();
	// The factor has exactly one contiguous coefficient per predecessor
	// in path order. No lookup of the predecessor's own depth is needed.
	const int Packed=Subset.IsEmpty()?Packets.Num()*4:0;
	for (int K=N-1;K>=Packed;--K)
	{
		const int I=Subset.IsEmpty()?K:Subset[K];
		const double U=V[I];
		if (U==0.) continue;
		const auto& Axis=Axes[I];
		const auto* Path=Model.Links[Axis.Node].Path.GetData();
		const double* Row=Mass.GetData()+Axis.Offset;
		for (int J=0;J<Axis.Depth;++J) V[Path[J]]-=Row[J]*U;
		V[I]=U/Row[Axis.Depth];
	}
	if (Packed) SubstitutePackets(V);
	for (int K=Packed;K<N;++K)
	{
		const int I=Subset.IsEmpty()?K:Subset[K];
		const auto& Axis=Axes[I];
		const auto* Path=Model.Links[Axis.Node].Path.GetData();
		const double* Row=Mass.GetData()+Axis.Offset;
		double U=V[I];
		for (int J=0;J<Axis.Depth;++J) U-=Row[J]*V[Path[J]];
		V[I]=U;
	}
}
namespace Projection
{
void Activate(const FModel& Model,FStep& Step,FRow& Row)
{
	if (Row.Effective>=0.) return;
	Row.Response.Init(0.,Model.Axes.Num());
	Row.ActiveAxes.Reset();
	TArray<int,TInlineAllocator<4>> Touched;
	for (const auto& E:Row.J)
	{
		Row.Response[E.Column]+=E.Value;
		Touched.AddUnique(Model.Axes[E.Column].Block);
	}
	if (Touched.IsEmpty()) {Row.Effective=0.;return;}
	if (Step.Anchors.IsEmpty() && Touched.Num()!=Model.Blocks.Num())
		for (int B:Touched) Row.ActiveAxes.Append(Model.Blocks[B]);
	const int Count=Row.ActiveAxes.IsEmpty()?Model.Axes.Num():Row.ActiveAxes.Num();
	Step.ActivatedAxes+=Count;
	Step.UntouchedAxes+=Model.Axes.Num()-Count;
	// Reuse a unit inverse column already formed for the current coupled
	// domain. Both the inertia change and any new anchor invalidate it.
	if (Row.J.Num()==1 && FMath::Abs(Row.J[0].Value)==1. && Step.ValidColumns[Row.J[0].Column])
	{
		const auto& Unit=Step.LocalColumns[Row.J[0].Column];
		const double Sign=Row.J[0].Value;
		for (int I=0;I<Unit.Num();++I) Row.Response[I]=Unit[I]*Sign;
	}
	else Step.Solve(Model,Row.Response,Row.ActiveAxes);
	// Once per activation, prove that traversing the full columns would
	// write zeros outside these blocks. A streaming update then avoids
	// both indexed scatters and the second pass over the velocity.
	const int Width=Model.Axes.Num();
	if (Row.ActiveAxes.Num()*3>=Width && Width)
	{
		bool Independent=true;
		for (int I=0;I<Width && Independent;++I)
			if (Row.Response[I]!=0. && !Touched.Contains(Model.Axes[I].Block)) Independent=false;
		if (Independent) Row.ActiveAxes.Reset();
	}
	Row.Effective=FMath::Max(0.,Row.Dot(Row.Response));
}
void Apply(FRow& R,double Value,TArray<double>& V)
{
	if (R.Impact>0.) Value=FMath::Max(Value,R.Impact);
	const double Change=Value-R.Impulse;
	if (!Change) return;
	if (R.ActiveAxes.Num()) for (int J:R.ActiveAxes) V[J]+=R.Response[J]*Change;
	else
	{
		const double* RESTRICT Column=R.Response.GetData();
		double* RESTRICT Velocity=V.GetData();
		const auto Scale=VectorLoadDouble1(&Change);
		int J=0;
		for (;J+4<=V.Num();J+=4)
			VectorStore(VectorAdd(VectorLoad(Velocity+J),VectorMultiply(VectorLoad(Column+J),Scale)),Velocity+J);
		for (;J<V.Num();++J) Velocity[J]+=Column[J]*Change;
	}
	R.Impulse=Value;
}
// Resolve the nearly one-dimensional disk in its principal frame. A
// pseudoinverse alone loses externally imposed slip in the null direction.
// Forming (a+l)(b+l)-c^2 instead loses l exactly where that slip matters.
static void GuidedShear(double A,double B,double C,double Rx,double Ry,double Static,double Dynamic,
	double& U,double& T,bool& Kinetic)
{
	const double High=.5*(A+B+FMath::Sqrt((A-B)*(A-B)+4.*C*C));
	const double Low=FMath::Max(0.,(A*B-C*C)/High);
	const double X=A>=B?High-B:C,Y=A>=B?C:High-A;
	const double Norm=FMath::Sqrt(X*X+Y*Y);
	const double Cos=X/Norm,Sin=Y/Norm;
	const double M=Cos*Rx+Sin*Ry,N=Cos*Ry-Sin*Rx;
	const double Along=M/High;
	const double Across=FMath::Abs(N)<=1.e-10 ? 0. : (Low>0.?N/Low:DBL_MAX);
	if (FMath::Abs(Across)<=Static && Along*Along+Across*Across<=Static*Static)
	{
		U=Cos*Along-Sin*Across;
		T=Sin*Along+Cos*Across;
		return;
	}
	Kinetic=true;
	// The caller has already tried a sticking reaction. Once sliding,
	// a zero kinetic coefficient must release that whole trial impulse.
	if (Dynamic<=0.) { U=T=0.; return; }
	if (FMath::Abs(N)<=1.e-10)
	{
		U=Cos*FMath::Sign(M)*Dynamic;
		T=Sin*FMath::Sign(M)*Dynamic;
		return;
	}
	// Bound the multiplier from either component and from the complete
	// right side. This also works when the weak eigenvalue is exactly zero.
	double L=FMath::Max3(0.,FMath::Abs(M)/Dynamic-High,FMath::Abs(N)/Dynamic-Low);
	double R=FMath::Sqrt(M*M+N*N)/Dynamic;
	const double Radius2=Dynamic*Dynamic;
	for (int I=0;I<64;++I)
	{
		const double S=.5*(L+R);
		if (!(S>L && S<R)) break;
		const double P=M/(High+S),Q=N/(Low+S);
		if (P*P+Q*Q>Radius2) L=S;
		else R=S;
	}
	const double P=M/(High+R),Q=N/(Low+R);
	U=Cos*P-Sin*Q;
	T=Sin*P+Cos*Q;
}

// A single 2-D Coulomb projection for the original and condensed
// metric. Both use the static stopping test and the kinetic disk.
void TangentImpulse(double A,double B,double C,double Rx,double Ry,double Static,double Dynamic,
	double& U,double& T,bool& Kinetic)
{
	Kinetic=false;
	U=T=0.;
	const double Trace=A+B;
	// A guide can remove both tangent DOFs while the opposing surface
	// still slides. Zero tangential mobility does not remove the load.
	// The reaction then does work on the prescribed boundary only.
	if (Static>0. && Trace<=0.)
	{
		const double Speed=FMath::Sqrt(Rx*Rx+Ry*Ry);
		if (Speed>1.e-10)
		{
			Kinetic=true;
			U=Dynamic*(Rx/Speed);
			T=Dynamic*(Ry/Speed);
		}
		return;
	}
	if (Static>0. && Trace>0.)
	{
		auto Project=[&](double Lambda)
		{
			const double D=(A+Lambda)*(B+Lambda)-C*C;
			if (D>Trace*Trace*1.e-14)
			{
				U=((B+Lambda)*Rx-C*Ry)/D;
				T=((A+Lambda)*Ry-C*Rx)/D;
			}
			else
			{
				// Moore-Penrose on a rank one tangent response.
				U=(A*Rx+C*Ry)/(Trace*Trace);
				T=(C*Rx+B*Ry)/(Trace*Trace);
			}
			return U*U+T*T;
		};
		const double Size=Project(0.);
		const double Kinematic=FMath::Square(A*U+C*T-Rx)+FMath::Square(C*U+B*T-Ry);
		// Keep the minimum-norm solution when the blocked direction is at
		// rest. Only an unresolved slip needs the principal-frame solve.
		if (Kinematic>1.e-20 && A*B-C*C<=Trace*Trace*1.e-14)
		{
			GuidedShear(A,B,C,Rx,Ry,Static,Dynamic,U,T,Kinetic);
			return;
		}
		if (Size>Static*Static || Kinematic>1.e-20)
		{
			Kinetic=true;
			if (Dynamic<=0.) U=T=0.;
			else
			{
				const double Target=Dynamic*Dynamic;
				double L=0.,H=FMath::Sqrt(Rx*Rx+Ry*Ry)/Dynamic;
				if (FMath::Abs(A-B)+FMath::Abs(C)<Trace*1.e-13)
					Project(FMath::Max(0.,H-A));
				else
				{
					// Bracket the spectral multiplier by the largest/smallest
					// eigenvalues. Newton on 1/|p| has a finite slope even when
					// the disk is tiny. Never return the outside of the disk.
					const double Disc=FMath::Sqrt((A-B)*(A-B)+4.*C*C);
					L=FMath::Max(0.,H-.5*(Trace+Disc));
					H=FMath::Max(0.,H-.5*(Trace-Disc));
					double Lambda=H;
					bool AtSolution=false;
					for (int Iter=0;Iter<40;++Iter)
					{
						const double Norm2=Project(Lambda);
						// Newton often lands one ULP outside the circle.
						// Normalize that solution on exit, instead of
						// bisecting the entire bracket again.
						if (FMath::Abs(Norm2-Target)<=Target*1.e-12) { AtSolution=true; break; }
						if (Norm2>Target) L=Lambda;
						else H=Lambda;
						const double XY=(B+Lambda)*U*U-2.*C*U*T+(A+Lambda)*T*T;
						const double Det=(A+Lambda)*(B+Lambda)-C*C;
						const double Next=XY>0. ? Lambda+(FMath::Sqrt(Norm2)/Dynamic-1.)*Norm2*Det/XY : L;
						Lambda=(Next>L && Next<H && Iter<8)?Next:.5*(L+H);
					}
					if (!AtSolution) Project(H);
					const double Norm=FMath::Sqrt(U*U+T*T);
					if (Norm>Dynamic){ U*=Dynamic/Norm; T*=Dynamic/Norm; }
				}
			}
		}
	}
}
// Two coupled tangent rows, always immediately following their normal. Use
// a metric projection onto the Coulomb disk, not two independent box clamps.
static double Tangents(const FModel& Model,FStep& Step,FRow& N,FRow& X,FRow& Y,TArray<double>& V)
{
	N.Kinetic=false;
	if (N.Impulse<=0. && !X.Impulse && !Y.Impulse) return 0.;
	if (X.Effective<0.) Activate(Model,Step,X);
	if (Y.Effective<0.) Activate(Model,Step,Y);
	if (X.TangentCross==DBL_MAX) X.TangentCross=Step.Mobility(X,Y);
	const double A=X.Effective,B=Y.Effective,C=X.TangentCross;
	const double X0=X.Impulse,Y0=Y.Impulse;
	// Remove the old block from the other rows' response. The minimizer of
	// 1/2 p^T W p - r^T p satisfies (W + lambda I)p = r.
	// Preserve each row's accumulation order while scheduling the two
	// independent reductions together. The two directions may have
	// different zero coefficients, so keep their actual column indices.
	double XV=0.,YV=0.;
	const int Count=X.J.Num();
	if (Count>3 && Count==Y.J.Num())
	{
		const FEntry* const Ux=X.J.GetData();
		const FEntry* const Uy=Y.J.GetData();
		const double* const Velocity=V.GetData();
		int I=0;
		for (;I+2<=Count;I+=2)
		{
			const double Ax=Ux[I].Value*Velocity[Ux[I].Column],Ay=Uy[I].Value*Velocity[Uy[I].Column];
			const double Cx=Ux[I+1].Value*Velocity[Ux[I+1].Column],Cy=Uy[I+1].Value*Velocity[Uy[I+1].Column];
			XV+=Ax; YV+=Ay; XV+=Cx; YV+=Cy;
		}
		if (I<Count)
		{
			XV+=Ux[I].Value*Velocity[Ux[I].Column];
			YV+=Uy[I].Value*Velocity[Uy[I].Column];
		}
	}
	else {XV=X.Dot(V);YV=Y.Dot(V);}
	const double Rx=X.Target-XV+A*X0+C*Y0;
	const double Ry=Y.Target-YV+C*X0+B*Y0;
	const double Static=N.Impulse*N.MuStatic,Dynamic=N.Impulse*N.Mu;
	double U,T;
	TangentImpulse(A,B,C,Rx,Ry,Static,Dynamic,U,T,N.Kinetic);
	// The two shears use the same pre-update velocity. Preserve the
	// accumulation order, loading each velocity component only once.
	const double Dx=U-X0,Dy=T-Y0;
	if (Dx && Dy && X.ActiveAxes.IsEmpty() && Y.ActiveAxes.IsEmpty()
		&& X.Response.Num()==V.Num() && Y.Response.Num()==V.Num())
	{
		double* RESTRICT Vel=V.GetData();
		const double* RESTRICT P=X.Response.GetData();
		const double* RESTRICT Q=Y.Response.GetData();
		// Four independent columns. Keep x then y within each column,
		// including the unaligned tail, exactly as in the scalar update.
		const auto Left=VectorLoadDouble1(&Dx),Right=VectorLoadDouble1(&Dy);
		int I=0;
		for (;I+4<=V.Num();I+=4)
		{
			const auto AlongX=VectorAdd(VectorLoad(Vel+I),VectorMultiply(Left,VectorLoad(P+I)));
			VectorStore(VectorAdd(AlongX,VectorMultiply(Right,VectorLoad(Q+I))),Vel+I);
		}
		for (;I<V.Num();++I) Vel[I]=(Vel[I]+Dx*P[I])+Dy*Q[I];
		X.Impulse=U;
		Y.Impulse=T;
	}
	else
	{
		Apply(X,U,V);
		Apply(Y,T,V);
	}
	return FMath::Max(FMath::Abs(A*(U-X0)+C*(T-Y0)),FMath::Abs(C*(U-X0)+B*(T-Y0)));
}
// Seed simultaneous, coplanar compression in the direction of the
// complete normal residual. Its exact line minimizer is |r|²/(r' W r).
// A symmetric support then starts in balance, without introducing
// artificial torque and cancelling tangential loads through row order.
// The complete unilateral and friction solve still follows.
static void ShareCompression(const FModel& Model,FStep& Step,TArray<FRow>& Rows,
	TConstArrayView<int32> Indices)
{
	struct FArrival { int32 I; double Speed; };
	TArray<FArrival,TInlineAllocator<16>> Active;
	auto& V=Step.Predicted;
	for (int I:Indices)
	{
		auto& R=Rows[I];
		if (R.Compliant() || R.Category!=FRow::ECategory::Contact || R.Impulse>0. || R.Impact>0. || R.J.IsEmpty()) continue;
		const double Error=R.Target-R.Dot(V);
		if (Error>1.e-12) Active.Add({I,Error});
	}
	if (Active.Num()<2) return;
	// The same flat support has its equal-pressure mode in this
	// direction. A cluster of unrelated normals can be nearly singular.
	for (const auto& Item:Active)
		if (FMath::Abs(Item.Speed-Active[0].Speed)>1.e-9*(1.+Item.Speed)) return;
	TArray<double,TInlineAllocator<192>> Direction;
	Direction.Init(0.,V.Num());
	double Slope=0.,Direct=0.;
	for (auto [I,Error]:Active)
	{
		auto& R=Rows[I];
		Activate(Model,Step,R);
		if (R.Effective<=0.) return;
		for (int J=0;J<V.Num();++J) Direction[J]+=Error*R.Response[J];
		Slope+=Error*Error;
		Direct+=Error*Error*R.Effective;
	}
	double Quadratic=0.;
	for (auto [I,Error]:Active) Quadratic+=Error*Rows[I].Dot(Direction);
	if (!(Quadratic>.05*Direct)) return;
	const double StepSize=Slope/Quadratic;
	for (auto [I,Error]:Active)
	{
		auto& R=Rows[I];
		Step.Reaction(FStep::ViaSeed,I,R,Error*StepSize);
		Apply(R,Error*StepSize,V);
	}
}
// Correct a coupled set in the normalized constraint-space metric. Pivoted
// Cholesky factors only independent rows. All rows (including redundant
// ones) are subsequently measured. No geometric inconsistency is inferred.
static bool Correct(FStep& Step,TArray<FRow>& Rows,TArray<double>& V,TConstArrayView<int32> Indices)
{
	bool Changed=false;
	TArray<FRow*,TInlineAllocator<96>> List;
	auto* const First=Rows.GetData();
	for (int I:Indices)
	{
		auto& R=First[I];
		if (!R.Compliant() && R.Category!=FRow::ECategory::Friction && R.Impact==0. && R.Effective>0. && (R.Bilateral || R.Impulse>0.)) List.Add(&R);
	}
	const int N=List.Num();
	auto* const Active=List.GetData();
	if (N<2) return false;
	TArray<double,TInlineAllocator<96>> X,D;
	auto& G=Step.BlockWork;
	// Split disconnected sets before reserving quadratic storage.
	TArray<int,TInlineAllocator<96>> Labels;
	Labels.Init(INDEX_NONE,N);
	int Count=0,Unassigned=N;
	for (int Root=0;Root<N;++Root)
	{
		if (Labels[Root]>=0) continue;
		TArray<int,TInlineAllocator<96>> Order;
		Order.Add(Root);
		Labels[Root]=Count;
		--Unassigned;
		for (int H=0;Unassigned && H<Order.Num();++H)
		{
			const auto& A=*Active[Order[H]];
			for (int J=0;J<N;++J) if (Labels[J]<0 && Step.Mobility(*Active[J],A)!=0.)
			{
				Labels[J]=Count;
				--Unassigned;
				Order.Add(J);
			}
		}
		++Count;
		const int C=Order.Num();
		if (C<2) continue;
		auto* const Block=Order.GetData();
		X.SetNumUninitialized(C);
		D.SetNumUninitialized(C);
		// Only materialize the columns chosen by the rank test. A dense
		// contact patch can have hundreds of witnesses but only a handful
		// of independent motions. Keep every row in the residual checks.
		TArray<double,TInlineAllocator<96>> Diag,Residuals;
		Diag.SetNumUninitialized(C);
		Residuals.SetNumUninitialized(N);
		double* const Miss=Residuals.GetData();
		G.Reset();
		double* const Normalize=D.GetData();
		double* const Solution=X.GetData();
		double* const Pivots=Diag.GetData();
		for (int I=0;I<C;++I)
		{
			const auto& A=*Active[Block[I]];
			Normalize[I]=1./FMath::Sqrt(A.Effective);
			Miss[Block[I]]=A.Target-A.Dot(V);
			Solution[I]=Miss[Block[I]]*Normalize[I];
			Pivots[I]=A.Effective*Normalize[I]*Normalize[I];
		}
		int Rank=0;
		for (;Rank<C;++Rank)
		{
			int P=Rank;
			for (int I=Rank+1;I<C;++I) if (Pivots[I]>Pivots[P]) P=I;
			// Treat nearly dependent directions as a single acceleration
			// subspace. Every omitted row remains in the projected sweep.
			if (Pivots[P]<1.e-5) break;
			if (P!=Rank)
			{
				for (int J=0;J<Rank;++J) Swap(G.GetData()[J*C+P],G.GetData()[J*C+Rank]);
				Swap(Block[P],Block[Rank]);
				Swap(Solution[P],Solution[Rank]);
				Swap(Normalize[P],Normalize[Rank]);
				Swap(Pivots[P],Pivots[Rank]);
			}
			const auto& Basis=*Active[Block[Rank]];
			const int Base=G.AddUninitialized(C);
			const double Pivot=G.GetData()[Base+Rank]=FMath::Sqrt(Pivots[Rank]);
			// Use the same reciprocal for the pivot and its entire column.
			// A separately rounded division changes the active contact set.
			const double InversePivot=1./Pivot;
			Solution[Rank]*=InversePivot;
			double* const Column=G.GetData()+Base;
			for (int I=Rank+1;I<C;++I)
				Column[I]=Step.Mobility(*Active[Block[I]],Basis)*Normalize[I]*Normalize[Rank];
			// Stream the stored columns in order. Each trailing element
			// subtracts the same products in the same pivot order.
			for (int J=0;J<Rank;++J)
			{
				const double* RESTRICT Prior=G.GetData()+J*C;
				const double Multiplier=Prior[Rank];
				const auto Weight=VectorSetDouble1(Multiplier);
				int I=Rank+1;
				for (;I+3<C;I+=4)
					VectorStore(VectorSubtract(VectorLoad(Column+I),VectorMultiply(Weight,VectorLoad(Prior+I))),Column+I);
				for (;I<C;++I) Column[I]-=Multiplier*Prior[I];
			}
			int Tail=Rank+1;
			const auto Factor=VectorSetDouble1(InversePivot),Rhs=VectorSetDouble1(Solution[Rank]);
			for (;Tail+3<C;Tail+=4)
			{
				const auto Entries=VectorMultiply(VectorLoad(Column+Tail),Factor);
				VectorStore(Entries,Column+Tail);
				VectorStore(VectorSubtract(VectorLoad(Pivots+Tail),VectorMultiply(Entries,Entries)),Pivots+Tail);
				VectorStore(VectorSubtract(VectorLoad(Solution+Tail),VectorMultiply(Entries,Rhs)),Solution+Tail);
			}
			for (int I=Tail;I<C;++I)
			{
				const double Entry=Column[I]*=InversePivot;
				Pivots[I]-=Entry*Entry;
				Solution[I]-=Entry*Solution[Rank];
			}
		}
		Step.NormalRank+=Rank;Step.NormalSize+=C;
		for (int I=Rank-1;I>=0;--I)
		{
			const double* const Column=G.GetData()+I*C;
			double Value=Solution[I];
#if defined(_MSC_VER) && !defined(__clang__)
			#pragma loop(no_vector)
#endif
			for (int J=I+1;J<Rank;++J) Value-=Column[J]*Solution[J];
			Solution[I]=Value/Column[I];
		}
		double Scale=1.,Work=0.,Norm=0.;
		bool Pressurizing=false;
		for (int I=0;I<Rank;++I)
		{
			const auto& A=*Active[Block[I]];
			const double Delta=Solution[I]*Normalize[I];
			Pressurizing|=Delta>0. && A.Category==FRow::ECategory::Contact;
			Work+=Delta*Miss[Block[I]];
			Norm+=Solution[I]*Solution[I];
			Solution[I]=Delta;
			if (!A.Bilateral && Delta<0.) Scale=FMath::Min(Scale,-A.Impulse/Delta);
		}
		// Do not accelerate pressure predominantly in a cancellation
		// mode. Leave unresolved directions with the exact scalar rows.
		const double MinEnergy=(Pressurizing?1./1024.:1.e-5)*Norm;
		if (!(Work>MinEnergy)) continue;
		ReleaseBounds(Rank,V,Normalize,Work,MinEnergy,Scale,
			[&](int I)->const FRow& {return *Active[Block[I]];},
			[&](int I)->double& {return Solution[I];},
			[&](int I,int J){return G.GetData()[J*C+I];});
		for (int I=0;I<Rank;++I)
		{
			auto& A=*Active[Block[I]];
			const double Total=A.Impulse+Solution[I]*Scale;
			Changed|=Total!=A.Impulse;
			Step.Reaction(FStep::ViaNormal,int32(&A-First),A,Total);
			Apply(A,A.Bilateral?Total:FMath::Max(0.,Total),V);
		}
	}
	return Changed;
}

// For fixed neighbours remove n from the effective mass first. On the
// sliding branch shear is antiparallel to slip, so the remaining unknown
// is the nonnegative scalar slip speed per unit of tangential impulse.
static double BalanceContact(const FModel& Model,FStep& S,FRow& N,FRow& X,FRow& Y,TArray<double>& V)
{
	if (N.Compliant()) return Tangents(Model,S,N,X,Y,V);
	const double E=N.Effective;
	if (!(E>0.) || (N.Impulse==0. && X.Impulse==0. && Y.Impulse==0. && N.Dot(V)>=N.Target)) return 0.;
	Activate(Model,S,X);
	Activate(Model,S,Y);
	if (X.TangentCross==DBL_MAX) X.TangentCross=S.Mobility(X,Y);
	const double A=X.Effective,B=Y.Effective,C=X.TangentCross;
	const double L=S.Mobility(N,X),M=S.Mobility(N,Y);
	const double Req=N.Target-N.Dot(V)+E*N.Impulse+L*X.Impulse+M*Y.Impulse;
	const double U=X.Target-X.Dot(V)+L*N.Impulse+A*X.Impulse+C*Y.Impulse;
	const double T=Y.Target-Y.Dot(V)+M*N.Impulse+C*X.Impulse+B*Y.Impulse;
	double P=N.Impact,R=0.,Q=0.;
	bool Moving=false;
	if (P>0.) TangentImpulse(A,B,C,U-L*P,T-M*P,P*N.MuStatic,P*N.Mu,R,Q,Moving);
	if (Req>E*P+L*R+M*Q)
	{
		const double Ax=A-L*L/E,By=B-M*M/E,Cxy=C-L*M/E;
		const double Tx=U-L*Req/E,Ty=T-M*Req/E;
		auto Evaluate=[&](double Lambda)
		{
			const double D=(Ax+Lambda)*(By+Lambda)-Cxy*Cxy;
			if (D<=1.e-13*FMath::Max(A,B)*FMath::Max(A,B)) return false;
			R=((By+Lambda)*Tx-Cxy*Ty)/D;
			Q=((Ax+Lambda)*Ty-Cxy*Tx)/D;
			P=(Req-L*R-M*Q)/E;
			return FMath::IsFinite(P) && FMath::IsFinite(R) && FMath::IsFinite(Q);
		};
		Moving=false;
		if (!Evaluate(0.) || P<N.Impact || R*R+Q*Q>FMath::Square(P*N.MuStatic))
		{
			// Zero or singular response can have no sliding root in this
			// chart. In that case retain the ordinary two dimensional update.
			if (Req<=E*N.Impact || !(N.Mu>0.)) return Tangents(Model,S,N,X,Y,V);
			double Low=0.,High=FMath::Max3(A,B,FMath::Sqrt(Tx*Tx+Ty*Ty)*E/(N.Mu*Req));
			auto InDisk=[&](double D){return Evaluate(D) && P>=N.Impact && R*R+Q*Q<=FMath::Square(P*N.Mu);};
			int Tries=0;
			while (!InDisk(High))
			{
				if (++Tries>16) return Tangents(Model,S,N,X,Y,V);
				High*=2.;
			}
			++S.StopSlides;
			// Compare the same disk in homogeneous impulse coordinates.  The
			// determinant is positive on this chart. Keep the scalar evaluation
			// for cancellation, extreme magnitudes and final reconstruction.
			const double DetMin=1.e-13*FMath::Max(A,B)*FMath::Max(A,B);
			const double E2=E*E,Mu2=N.Mu*N.Mu;
			const double Floor=E*N.Impact;
			// In homogeneous coordinates the determinant and the normal
			// numerator are quadratics, the two shear numerators linear.
			// Bound rounding over [0,High] once. Only use the polynomial
			// signs away from the boundary; keep the original disk test
			// and reconstruction for ambiguous or extreme data.
			const double D0=Ax*By-Cxy*Cxy,D1=Ax+By;
			const double X0=By*Tx-Cxy*Ty,Y0=Ax*Ty-Cxy*Tx;
			const double P0=Req*D0-L*X0-M*Y0,P1=Req*D1-L*Tx-M*Ty;
			const double S0=E2*(X0*X0+Y0*Y0),S1=2.*E2*(Tx*X0+Ty*Y0),S2=E2*(Tx*Tx+Ty*Ty);
			const double Den=(FMath::Abs(Ax)+High)*(FMath::Abs(By)+High)+Cxy*Cxy;
			const double Ux=(FMath::Abs(By)+High)*FMath::Abs(Tx)+FMath::Abs(Cxy*Ty);
			const double Uy=(FMath::Abs(Ax)+High)*FMath::Abs(Ty)+FMath::Abs(Cxy*Tx);
			const double MaxP=(FMath::Abs(Req)+Floor)*Den+FMath::Abs(L)*Ux+FMath::Abs(M)*Uy;
			const double MaxError=1.e-12*(Mu2*MaxP*MaxP+E2*(Ux*Ux+Uy*Uy));
			auto Feasible=[&](double D)
			{
				const double Det=D0+D*(D1+D);
				const double Load=P0+D*(P1+Req*D);
				const double Error=S0+D*(S1+S2*D)-Mu2*Load*Load;
				if (Det>DetMin+1.e-12*Den && Load>Floor*Det+1.e-12*MaxP &&
					MaxError>DBL_MIN && FMath::Abs(Error)>MaxError && FMath::IsFinite(Error))
					return Error<0.;
				return InDisk(D);
			};
			for (int K=0;K<36;++K)
			{
				const double D=.5*(Low+High);
				if (Feasible(D)) High=D; else Low=D;
			}
			InDisk(High);
			// A transition to a pressure below compression is not a root.
			if (R*R+Q*Q<FMath::Square(P*N.Mu)*.999999) return Tangents(Model,S,N,X,Y,V);
			Moving=true;
		}
	}
	const double Dp=P-N.Impulse,Dx=R-X.Impulse,Dy=Q-Y.Impulse;
	N.Kinetic=Moving;
	Apply(N,P,V);
	Apply(X,R,V);
	Apply(Y,Q,V);
	return FMath::Max3(FMath::Abs(E*Dp+L*Dx+M*Dy),FMath::Abs(L*Dp+A*Dx+C*Dy),FMath::Abs(M*Dp+C*Dx+B*Dy));
}

// Coulomb projection changes the same coupled velocity as a stop or a
// fixture. The last tangent update must not get the last word. Resolve the
// active support reactions in the same factored mass metric while keeping
// the accepted friction impulse inside its cone. This still updates impulses
// and momentum, never a position or an already integrated velocity.
static bool CloseSupports(const FModel& Model,FStep& S,const FState& State,double H,TArray<FRow>& Rows,TConstArrayView<int32> Batch,
	TArray<double>& V,TFunctionRef<bool()> Cancelled,FStep::FSurfaceUpdate* Update)
{
	// Treat each normal and its shear as one load. A shear from the
	// previous iteration is not a lower bound for the next pressure:
	// both can disappear on release. Only an actual impact has a floor.
	TArray<int32,TInlineAllocator<160>> Active,Joints;
	TArray<int32,TInlineAllocator<16>> Friction;
	for (int I:Batch)
	{
		const auto& R=Rows[I];
		if (R.Category==FRow::ECategory::Friction || R.J.IsEmpty()) continue;
		Active.Add(I);
		if (R.Category!=FRow::ECategory::Contact) Joints.Add(I);
		else if (R.MuStatic>0.) Friction.Add(I);
	}
	const double ContactRate=FRow::ContactRate(H);

	// Stop the coupled sweeps at motion scale. The final joint-only
	// sweep still resolves the original bounds without relaxing them.
	const auto NeedsSweep=[&](TConstArrayView<int32> Selection,bool JointOnly=false)
	{
		for (int I:Selection)
		{
			const auto& R=Rows[I];
			const double Miss=R.Error(State,H,V);
			// An unloaded unilateral row can open. A positive supporting
			// impulse may not pull an opening patch back into contact.
			const double Normal=R.Category==FRow::ECategory::Contact ?
				R.SupportError(Miss) :
				R.Bilateral || R.Impulse>R.Impact ? FMath::Abs(Miss) : Miss;
			if (Normal>(JointOnly ? R.ClosingRate(Model,H) : ContactRate)) return true;
		}
		return false;
	};
	int Refits=0;
	auto Drift=[&]()
	{
		if (!Update || Refits==4) return false;
		++Refits;
		return (*Update)(Refits==4?65:64,Batch);
	};
	Drift();
	// The dense normal block is a predictor. In a redundant active
	// patch, repeated rejection of its null direction is expensive.
	// Every row and disk still receives the ordinary signed updates.
	// Let those change the active face before refactoring the block.
	int RetryAfter=0;
	auto Sweep=[&](TConstArrayView<int32> Selection,int Pass)
	{
		++S.Iterations;
		++S.StopIterations;
		const double ProjectStart=FPlatformTime::Seconds();
		for (int I:Selection)
		{
			auto& R=Rows[I];
			if (R.J.IsEmpty()) continue;
			if (R.Region && S.EnforceRegion(Model,State,H,R)) continue;
			if (R.Envelope && S.EnforceEnvelope(Model,State,H,R)) continue;
			if (R.Compliant())
			{
				const double Speed=R.Dot(V);
				if (R.UnloadedAt(Speed,H)) continue;
				if (R.Effective<0.) Activate(Model,S,R);
				Apply(R,R.LoadAt(Speed,H),V);
				continue;
			}
			const double Delta=R.Target-R.Dot(V);
			if (!R.Bilateral && R.Impulse==0. && Delta<=0.) continue;
			Activate(Model,S,R);
			if (R.Effective<=0.) continue;
			const double Want=R.Impulse+Delta/R.Effective;
			S.Reaction(FStep::ViaScalar,I,R,Want);
			Apply(R,R.Bilateral ? Want : FMath::Max(0.,Want),V);
		}
		const double BeginCorrection=FPlatformTime::Seconds();
		S.StopProjectSeconds+=BeginCorrection-ProjectStart;
		if (Pass>=RetryAfter || Pass==23)
		{
			const bool Applied=Correct(S,Rows,V,Selection);
			RetryAfter=Pass+(Applied?1:4);
		}
		S.StopCorrectionSeconds+=FPlatformTime::Seconds()-BeginCorrection;
	};
	// A distributed patch has many equivalent pressure distributions.
	// Judge the effect of another sweep at the original contact sites,
	// separately from the intrinsic limit cleanup below. Retain the
	// full solve for open rigid contacts and changing active sets.
	const bool Distributed=Friction.Num()>32 &&
		Friction.ContainsByPredicate([&](int I){return Rows[I].Compliant();});
	const double PatchRate=FMath::Min(.006,.5*FRow::RefitDistance/H);
	auto StablePatch=[&]()
	{
		double Work=0.,Capacity=0.;
		for (int I:Active)
		{
			const auto& N=Rows[I];
			const double E=N.Error(State,H,V);
			if (N.Category!=FRow::ECategory::Contact)
			{
				// Intrinsic stops are solved once more in their own metric.
				// Never drop a prescribed row or a large closing motion.
				const double Miss=N.Bilateral || N.Impulse>N.Impact?FMath::Abs(E):E;
				double Allowed=N.ClosingRate(Model,H);
				if (N.Category==FRow::ECategory::Limit && !N.Region && !N.Envelope &&
					N.J.Num()==1 && FMath::Abs(N.J[0].Value)==1.)
					Allowed=(Model.Axes[N.J[0].Column].Slide ?
						FMotionResolution::EntryPosition : FMotionResolution::EntryRotation)/H;
				if (Miss>Allowed) return false;
				continue;
			}
			if (N.SupportError(E)>(N.Compliant()?PatchRate:ContactRate)) return false;
			if (N.MuStatic<=0. || N.Impulse<=0.) continue;
			const auto& X=Rows[I+1];
			const auto& Y=Rows[I+2];
			const double U=X.Dot(V)-X.Target,T=Y.Dot(V)-Y.Target;
			const double Radius=N.Impulse*(N.Kinetic?N.Mu:N.MuStatic);
			const double Dot=X.Impulse*U+Y.Impulse*T;
			Work+=FMath::Max(0.,Dot+Radius*FMath::Sqrt(U*U+T*T));
			Capacity+=Radius;
		}
		return Work<=ContactRate*Capacity;
	};
	bool More=NeedsSweep(Active);
	for (int Pass=0;More && Pass<24;++Pass)
	{
		if (Cancelled()) return false;
		Sweep(Active,Pass);
		const double FrictionStart=FPlatformTime::Seconds();
		double Slip=0.;
		for (int I:Friction) if (!Rows[I].J.IsEmpty())
			Slip=FMath::Max(Slip,BalanceContact(Model,S,Rows[I],Rows[I+1],Rows[I+2],V));
		S.StopFrictionSeconds+=FPlatformTime::Seconds()-FrictionStart;
		More=Slip>ContactRate || NeedsSweep(Active);
		if (More && Distributed && (Pass==0 || (Pass&3)==3))
		{
			// Coulomb updates can disturb the active joint rows. Close
			// these cheap rows before paying for a new sweep of the entire
			// surface. The last change of impulse is not the remaining
			// error: re-evaluate every support and disk at this velocity.
			for (int N=0;N<2 && NeedsSweep(Joints,true);++N) Sweep(Joints,-1);
			More=!StablePatch();
		}
		if ((!More || Pass==2 || Pass==5 || Pass==9) && Drift()) More=NeedsSweep(Active);
		// Joint closure and shear share the same inverse mass. Before
		// cutting a loaded step, polish the active branch at this h.
		if (Pass==21 && More && Update && Friction.Num()>=2 &&
			Joints.ContainsByPredicate([&](int I){return Rows[I].LoadedLimit();}) &&
			Friction.ContainsByPredicate([&](int I)
		{
			const auto& R=Rows[I];
			return !R.MovingPrimitive && R.NeedsSupportClosure(R.Target-R.Dot(V),H);
		}))
		{
			const double Start=FPlatformTime::Seconds();
			// Leave two ordinary passes to settle all original rows.
			for (int K=0;K<3;++K)
			{
				if (!Coupled(S,State,H,Rows,Active)) break;
				++S.CoupledSteps;
			}
			S.StopCorrectionSeconds+=FPlatformTime::Seconds()-Start;
		}
	}
	// Keep the simultaneous loads and close residual intrinsic stops in
	// their own metric. The outer step checks the new endpoint geometry.
	RetryAfter=0;
	for (int Pass=0;Pass<24 && NeedsSweep(Joints,true);++Pass)
	{
		if (Cancelled()) return false;
		Sweep(Joints,Pass);
	}
	// A final projection onto the joint manifold can undo a reaction
	// which was already balanced before that projection. Re-use this
	// block's exact mobilities, measured slip and warm impulses. This
	// applies just as much to one support as it does to many.
	auto Unbalanced=[&]()
	{
		for (int I:Active)
		{
			const auto& R=Rows[I];
			if (R.Category==FRow::ECategory::Contact && R.NeedsSupportClosure(R.Target-R.Dot(V),H)) return true;
		}
		return false;
	};
	if (Update && Unbalanced())
	{
		for (int Pass=0;Pass<3 && Unbalanced();++Pass)
		{
			if (Cancelled()) return false;
			const double Start=FPlatformTime::Seconds();
			const bool Corrected=Coupled(S,State,H,Rows,Active);
			S.StopCorrectionSeconds+=FPlatformTime::Seconds()-Start;
			if (Corrected) ++S.CoupledSteps;
			// Changes of sign can add a previously unloaded support, or
			// drop a saturated cone. Re-evaluate every actual inequality.
			Sweep(Active,Pass);
			for (int I:Friction) if (!Rows[I].J.IsEmpty())
				BalanceContact(Model,S,Rows[I],Rows[I+1],Rows[I+2],V);
			if (Drift()) Sweep(Active,Pass);
			for (int J=0;J<24 && NeedsSweep(Joints,true);++J)
			{
				if (Cancelled()) return false;
				Sweep(Joints,J);
			}
		}
	}
	return true;
}
// Reassess the full relative velocity after the joint/manifold solve.
// A valid disk bound alone is insufficient: on sliding the shear must
// oppose the final slip, and for sticking the final slip must vanish.
// The support function of the disk gives a non-negative residual in J.
struct FDefect
{
	double Shear=0.,Driving=0.,Closing=0.,HardRatio=0.;
	void Measure(const FModel& Model,const FState& State,double H,const TArray<FRow>& Rows,TConstArrayView<int32> Batch,const TArray<double>& V)
	{
		for (const int I:Batch)
		{
			const auto& R=Rows[I];
			if (R.Category==FRow::ECategory::Friction) continue;
			const double D=R.Error(State,H,V);
			if (R.Category!=FRow::ECategory::Contact)
			{
				HardRatio=FMath::Max(HardRatio,(R.Bilateral?FMath::Abs(D):D)/R.ClosingRate(Model,H));
				continue;
			}
			const double Normal=R.SupportError(D);
			Closing=FMath::Max(Closing,Normal);
			if (R.MuStatic<=0. || R.Impulse<=0.) continue;
			const auto& A=Rows[I+1];
			const auto& B=Rows[I+2];
			const double U=A.Dot(V)-A.Target,W=B.Dot(V)-B.Target;
			const double Dot=A.Impulse*U+B.Impulse*W;
			const double Radius=R.Impulse*(R.Kinetic?R.Mu:R.MuStatic);
			Driving+=FMath::Max(0.,Dot);
			Shear+=FMath::Max(0.,Dot+Radius*FMath::Sqrt(U*U+W*W));
		}
	}
};
// At a stop the tangent mobility J_t M^-1 J_t' is too large.
// Minimize friction work in the tangent space of the loaded joint
// manifold, at the actual settled normal pressure. Eliminate the stops
// only for the search direction. Restore their individual reactions by
// back substitution. An inactive stop, a curved surface or a different
// contact may invalidate the direction; check the entire block again.
static void FitShear(const FModel& Model,FStep& S,const FState& State,double H,TArray<FRow>& Rows,TConstArrayView<int32> Batch,
	TArray<double>& V,const FDefect& Best)
{
	constexpr int Capacity=128;
	int Hard[Capacity];
	double D[Capacity],*L[Capacity],Q[Capacity]{},A[Capacity],B[Capacity];
	int Width=0;
	TArray<int32,TInlineAllocator<32>> Loaded;
	for (const int I:Batch)
	{
		const auto& R=Rows[I];
		if (R.Compliant() || !(R.Effective>0.) || (!R.Bilateral && R.Impulse<=0.)) continue;
		if (R.Category==FRow::ECategory::Contact)
		{
			if (R.MuStatic>0. && Rows[I+1].Effective>=0. && Rows[I+2].Effective>=0.) Loaded.Add(I);
			// A rolling arrival has no shear until it has actually touched.
			// Preserve its loaded normal in this tangent update. Otherwise
			// the shear correction itself can detach the landing vertex.
			if (!R.Arrival || R.MuStatic>0.) continue;
		}
		else if (R.Category!=FRow::ECategory::Limit) continue;
		if (Width==Capacity) return;
		Hard[Width++]=I;
	}
	if (Loaded.IsEmpty()) return;
	S.BlockWork.SetNumUninitialized(Width*Width,EAllowShrinking::No);
	int Rank=0;
	auto Reduce=[&](const FRow& R,double* T,double Scale)
	{
		double Weight=0.;
		for (int J=0;J<Rank;++J)
		{
			double X=S.Mobility(R,Rows[Hard[J]])*D[J]*Scale;
			for (int K=0;K<J;++K) X-=T[K]*L[J][K];
			T[J]=X*L[J][J];
			Weight+=T[J]*T[J];
		}
		return Weight;
	};
	for (int I=0;I<Width;++I)
	{
		const auto& R=Rows[Hard[I]];
		const double Scale=1./FMath::Sqrt(R.Effective);
		double* T=S.BlockWork.GetData()+Rank*Width;
		const double Pivot=1.-Reduce(R,T,Scale);
		if (Pivot<1.e-8) continue;
		Hard[Rank]=Hard[I];
		L[Rank]=T;
		T[Rank]=1./FMath::Sqrt(Pivot);
		D[Rank++]=Scale;
	}
	struct FShear { int I; double X,Y; bool Slip; double DX,DY; };
	TArray<FShear,TInlineAllocator<16>> Saved;
	auto Unwind=[&]()
	{
		for (int I=Rank-1;I>=0;--I)
		{
			Q[I]*=L[I][I];
			for (int J=0;J<I;++J) Q[J]-=L[I][J]*Q[I];
			Q[I]*=D[I];
		}
	};
	// Initially the hard rows have already been closed. Accumulate the
	// small triangular-space corrections and apply them to the velocity
	// just once, instead of updating all generalized axes per active stop.

	S.ProjectedTrial=V;
	auto& Trial=S.ProjectedTrial;
	for (int I:Loaded)
	{
		auto& N=Rows[I];
		auto& X=Rows[I+1];
		auto& Y=Rows[I+2];
		const double U=X.Effective-Reduce(X,A,1.);
		const double W=Y.Effective-Reduce(Y,B,1.);
		double Cross=S.Mobility(X,Y),Tx=X.Target-X.Dot(Trial),Ty=Y.Target-Y.Dot(Trial);
		for (int J=0;J<Rank;++J)
		{
			Cross-=A[J]*B[J];
			Tx-=Q[J]*A[J];
			Ty-=Q[J]*B[J];
		}
		const double OldX=X.Impulse,OldY=Y.Impulse;
		const double Loss=FMath::Sqrt(Tx*Tx+Ty*Ty)*(N.Kinetic?N.Mu:N.MuStatic)*N.Impulse-(OldX*Tx+OldY*Ty);
		if (Loss<=1.e-10) continue;
		const double Radius=FMath::Max(X.Effective,Y.Effective);
		if (!(Radius>0.)) continue;
		// Use a proximal term on the *change* to handle nearly immobile
		// directions. It never enlarges the actual Coulomb disk.
		const double Pad=Radius*1.e-8;
		if (U+Pad<=0. || W+Pad<=0. || (U+Pad)*(W+Pad)<Cross*Cross) continue;
		double P,T;
		bool Slip;
		TangentImpulse(U+Pad,W+Pad,Cross,Tx+(U+Pad)*OldX+Cross*OldY,Ty+(W+Pad)*OldY+Cross*OldX,
			N.MuStatic*N.Impulse,N.Mu*N.Impulse,P,T,Slip);
		Saved.Add({I,OldX,OldY,N.Kinetic,P-OldX,T-OldY});
		N.Kinetic=Slip;
		for (int J=0;J<Rank;++J) Q[J]-=A[J]*(P-OldX)+B[J]*(T-OldY);
		Apply(X,P,Trial);
		Apply(Y,T,Trial);
	}
	if (Saved.IsEmpty()) return;
	Unwind();
	double Old[Capacity];
	// A joint unloading partway through the correction used to discard
	// the improvement on the entire island. Stop at that first bound.
	// Compliance and the Coulomb radii stay exactly as declared.
	double Fraction=1.;
	for (int J=0;J<Rank;++J)
	{
		auto& R=Rows[Hard[J]];
		Old[J]=R.Impulse;
		if (!R.Bilateral && Q[J]<-Old[J]) Fraction=FMath::Min(Fraction,Old[J]/-Q[J]);
		Apply(R,Old[J]+Q[J],Trial);
	}
	double Prior=1.;
	for (int Search=0;Search<6 && Fraction>1.e-8;++Search,Fraction*=.5)
	{
		if (Fraction<Prior)
		{
			// Scale both the tangential impulses and all their compensating
			// stop loads together. Reject an invalid static-to-kinetic change.
			bool Admissible=true;
			for (const auto& T:Saved)
			{
				const auto& N=Rows[T.I];
				const double X=T.X+Fraction*T.DX,Y=T.Y+Fraction*T.DY;
				const double Cap=(N.Kinetic?N.Mu:N.MuStatic)*N.Impulse;
				if (X*X+Y*Y>Cap*Cap*(1.+1.e-14)) { Admissible=false; break; }
				Rows[T.I+1].Impulse=X;
				Rows[T.I+2].Impulse=Y;
			}
			if (!Admissible) break;
			for (int J=0;J<Rank;++J)
			{
				auto& R=Rows[Hard[J]];
				const double Impulse=Old[J]+Fraction*Q[J];
				R.Impulse=R.Bilateral?Impulse:FMath::Max(0.,Impulse);
			}
			for (int J=0;J<V.Num();++J) Trial[J]=V[J]+(Fraction/Prior)*(Trial[J]-V[J]);
			Prior=Fraction;
		}
		FDefect After;
		After.Measure(Model,State,H,Rows,Batch,Trial);
		if (After.HardRatio<=FMath::Max(Best.HardRatio,1.) && After.Closing<=FMath::Max(Best.Closing,FRow::ContactRate(H)) &&
			After.Driving<=FMath::Max(Best.Driving,1.e-10) && After.Shear<Best.Shear)
		{
			Swap(V,Trial);
			++S.Polished;
			return;
		}
	}
	for (int J=0;J<Rank;++J) Rows[Hard[J]].Impulse=Old[J];
	for (auto T:Saved)
	{
		Rows[T.I+1].Impulse=T.X;
		Rows[T.I+2].Impulse=T.Y;
		Rows[T.I].Kinetic=T.Slip;
	}
}
static bool Finish(const FModel& Model,FStep& S,const FState& State,double H,TArray<FRow>& Rows,TConstArrayView<int32> Batch,
	TArray<double>& V,TFunctionRef<bool()> Cancelled,FStep::FSurfaceUpdate* Update)
{
	if (!CloseSupports(Model,S,State,H,Rows,Batch,V,Cancelled,Update)) return false;
	FDefect Best;
	Best.Measure(Model,State,H,Rows,Batch,V);
	if (Best.Shear>1.e-6 || Best.Driving>1.e-9)
	{
		++S.Tried;
		const double BeginShear=FPlatformTime::Seconds();
		FitShear(Model,S,State,H,Rows,Batch,V,Best);
		S.StopShearSeconds+=FPlatformTime::Seconds()-BeginShear;
	}
	return true;
}
}

void FStep::PrescribedVelocity(const FModel& Model,const FState& State,TConstArrayView<FRow> Rows,TArray<double>& Rates,bool Instant) const
{
	// A_ff dv_f = impulse_f - A_fc dv_c. Solve() applies this same
	// homogeneous mobility to every normal, tangent, stop and lock.
	if (DrivenAxes.Num())
	{
		for (const auto& R:Rows) if (R.Category==FRow::ECategory::Retained)
		{
			const int J=R.J[0].Column;
			Rates[J]=R.Target-State.V[J];
		}
		for (auto E:BoundaryTerms)
		{
			if (!Prescribed[E.I]) Rates[E.I]-=E.Value*Rates[E.J];
			else if (!Prescribed[E.J]) Rates[E.J]-=E.Value*Rates[E.I];
		}
	}
	Solve(Model,Rates);
	for (int I=0;I<Rates.Num();++I) Rates[I]+=State.V[I];
	if (DrivenAxes.Num())
		for (const auto& R:Rows) if (R.Category==FRow::ECategory::Retained)
			Rates[R.J[0].Column]=R.Target;
	for (const auto& A:Anchors)
	{
		const auto& Row=Rows[A.Row];
		A.AddTo(Rates,(Instant?Row.BoundarySpeed:Row.Target)-A.Read(Rates));
	}
}

bool FStep::Advance(const FModel& Model,FState& State,double H,TConstArrayView<double> Effort,
	TArray<FRow>& Rows,TFunctionRef<bool()> Cancelled,bool SameRows,FSurfaceUpdate* Update,double Forcing)
{
	++Calls;
	if (Forcing>0.) ++ResponseProbes;
	const int N=Model.Axes.Num();
	Predicted=Net;
	for (int I=0; I<N; ++I) Predicted[I]+=Effort[I]*H;
	PrescribedVelocity(Model,State,Rows,Predicted);
	Residual=0.;
	WithinResolution=true;
	Iterations=0;
	// Changing efforts or the drift RHS leaves J and constrained mobility
	// intact. Factor also clears this on replay and every new step size.
	const bool NewPanel=!SameRows || Products.IsEmpty();
	int32 Slots=0;
	for (auto& Row:Rows)
	{
		// Test cheap gap inequalities first. Inactive far limits require no
		// solve, even if the joint is coupled to other moving parts.
		// Fresh rows start uninitialized. Compression has already factored
		// some columns against this same mass; invalidate them only where
		// the constrained mobility changes, not on entering a projection.
		Row.Impulse=0.;
		// Retraction clears the row and its ticket. Other slots keep their
		// identities, even when contact rows move after a joint refit.
		if (NewPanel)
		{
			Row.ContactSlot=INDEX_NONE;
			Row.TangentCross=DBL_MAX;
			// Give the compact product table to actual loads first.
			// A patch with many cold faces can otherwise evict every
			// loaded tangent before the first projection.
			if (Slots<64 && (Row.Seed!=0. || Row.Impact>0.) &&
				(Row.Category==FRow::ECategory::Contact || Row.Category==FRow::ECategory::Friction) &&
				!Row.Region && !Row.Envelope && !Row.J.IsEmpty())
				Row.ContactSlot=Slots++;
		}
		if (Row.Category==FRow::ECategory::Retained || Row.Category==FRow::ECategory::Lock) { Row.Effective=0.; continue; }
		// Changes of tangent inside a solve can express A^-1 J^T as a sum
		// of unit columns. Canonicalise once before the next solve: replay
		// must get the same rounding as the live warm active set.
		if ((Row.Region || Row.Envelope) && Row.Effective>=0.)
		{
			Row.Effective=-1.;
			Projection::Activate(Model,*this,Row);
		}
		if (Row.Seed!=0. || Row.Impact>0.)
		{
			Projection::Activate(Model,*this,Row);
			if (Row.Effective>0.)
			{
				Reaction(ViaSeed,int32(&Row-Rows.GetData()),Row,FMath::Max(Row.Seed,Row.Impact));
				Projection::Apply(Row,Row.Seed,Predicted);
			}
		}
	}
	if (NewPanel)
	{
		for (auto& Row:Rows)
		{
			if (Slots==64) break;
			if (Row.ContactSlot<0 && (Row.Category==FRow::ECategory::Contact || Row.Category==FRow::ECategory::Friction) &&
				!Row.Region && !Row.Envelope && !Row.J.IsEmpty())
				Row.ContactSlot=Slots++;
		}
		Products.SetNumUninitialized(Slots,EAllowShrinking::No);
		for (auto& Panel:Products) Panel.Ready=0;
	}
	else ++ReusedPanels;
	Partition(Model,Rows);
	PeakRows=FMath::Max(PeakRows,Rows.Num());
	for (int Island:Order)
	{
		const auto& Batch=Batches[Island];
		if (Batch.IsEmpty()) continue;
		// Batches has one slot per root, including the empty ones after
		// contact joins two roots. Re-evaluate only this island's rows.
		auto* Surfaces=Update && (Order.Num()==1 || Batch.ContainsByPredicate([&](int I)
		{
			return Rows[I].Category==FRow::ECategory::Contact;
		})) ? Update : nullptr;
		// Only rows carrying reaction and rows violated by the current
		// velocity enter the iterative set. A conflict in a sleeping row
		// wakes that row, including either tangent through its normal.
		// Recheck the entire island before acceptance. The reduced set
		// changes the order of work, not the rows that must be satisfied.
		TArray<int32,TInlineAllocator<128>> Working;
		TArray<int32,TInlineAllocator<512>> Sleeping;
		TArray<int32,TInlineAllocator<8>> Worst;
		for (int I:Batch)
		{
			const auto& R=Rows[I];
			if (R.Category==FRow::ECategory::Friction) continue;
			if (R.Compliant() || R.Bilateral || R.Impulse>0.) Working.Add(I);
			else Sleeping.Add(I);
		}
		auto Wake=[&](bool All)
		{
			const auto Before=Working.Num();
			Worst.Reset();
			int Remaining=0;
			for (int I:Sleeping)
			{
				const auto& R=Rows[I];
				const double Miss=R.Error(State,H,Predicted);
				if (Miss<=1.e-10)
				{
					Sleeping[Remaining++]=I;
					continue;
				}
				if (R.Footprint.X<0 || All)
				{
					Working.Add(I);
					continue;
				}
				// A patch can contain hundreds of intersecting mesh faces.
				// Pick its most compressed witness first. All the others
				// are still checked against the velocity that results.
				int Keep=I;
				int* Found=Worst.FindByPredicate([&](int K){return Rows[K].Footprint==R.Footprint;});
				if (!Found) { Worst.Add(I); continue; }
				const auto& K=Rows[*Found];
				if (Miss>K.Target-K.Dot(Predicted)) Swap(Keep,*Found);
				Sleeping[Remaining++]=Keep;
			}
			Sleeping.SetNum(Remaining,EAllowShrinking::No);
			Working.Append(Worst);
			return Working.Num()>Before;
		};
		Wake(false);
		Projection::ShareCompression(Model,*this,Rows,Working);
		const double ContactRate=FRow::ContactRate(H);

		double LastError=DBL_MAX,Lowest=DBL_MAX;
		double PriorResidual=DBL_MAX;
		double ProbeTarget=0.;
		int PriorCount=0,NoImprovement=0;
		double StartSweep=FPlatformTime::Seconds();
		int Level=0,Last=63;
		// For a drift refit the same island has already completed its
		// projection. Continue while the new right hand side is improving,
		// but don't replay a stationary plateau before closing the hard
		// rows. Keep two sweeps including all previously sleeping witnesses.
		double PreviousBest=DBL_MAX;
		for (int Pass=0; Pass<=Last; ++Pass)
		{
			if (Cancelled()) return false;
			++Iterations;
			if (Pass==Last)
			{
				// The last fallback pass covers every normal/limit, even
				// one made active by the final tangential update.
				Working.Append(Sleeping);
				Sleeping.Reset();
			}
			else if (Pass>0 && ((Pass&3)==0 || Pass>=Last-3)) Wake(Pass>=Last/2);
			Selected+=Working.Num();
			Considered+=Working.Num()+Sleeping.Num();
			const double SweepStart=FPlatformTime::Seconds();
			for (int I:Working)
			{
				auto& R=Rows[I];
				if (R.Category==FRow::ECategory::Friction) continue;
				if (R.Region && EnforceRegion(Model,State,H,R)) continue;
				if (R.Envelope && EnforceEnvelope(Model,State,H,R)) continue;
				if (R.Compliant())
				{
					const double Speed=R.Dot(Predicted);
					if (R.UnloadedAt(Speed,H)) continue;
					if (R.Effective<0.) Projection::Activate(Model,*this,R);
					Projection::Apply(R,R.LoadAt(Speed,H),Predicted);
					continue;
				}
				const double Error=R.Target-R.Dot(Predicted);
				if (!R.Bilateral && R.Impulse==0. && Error<=0.) continue;
				Projection::Activate(Model,*this,R);
				if (!(R.Effective>0.)) continue;
				const double Want=R.Impulse+Error/R.Effective;
				Reaction(ViaScalar,I,R,Want);
				Projection::Apply(R,R.Bilateral ? Want : FMath::Max(0.,Want),Predicted);
			}
			SweepSeconds+=FPlatformTime::Seconds()-SweepStart;
			if (Pass==12 || Pass==36)
			{
				const double Entry=FPlatformTime::Seconds();
				Projection::Correct(*this,Rows,Predicted,Working);
				CorrectionSeconds+=FPlatformTime::Seconds()-Entry;
			}
			const double BeginFriction=FPlatformTime::Seconds();
			double Current=0.;
			for (int I:Working)
			{
				auto& R=Rows[I];
				if (R.Category==FRow::ECategory::Contact && R.MuStatic>0.)
					Current=FMath::Max(Current,Projection::Tangents(Model,*this,R,Rows[I+1],Rows[I+2],Predicted));
			}
			FrictionSeconds+=FPlatformTime::Seconds()-BeginFriction;
			// A warm predictor provides a direction, not the result.
			// One renewed normal + shear pass is enough when no sleeping
			// constraint has become active. Re-test the full set on commit.
			if (Forcing>0. && !Pass && SameRows && Working.Num()>96 &&
				Working.ContainsByPredicate([&](int I){return Rows[I].Compliant();}) && !Wake(true))
			{
				++ResponsePasses;
				break;
			}
			bool Unsettled=Current>ContactRate;
			for (int I:Working)
			{
				const auto& R=Rows[I];
				if (R.Category==FRow::ECategory::Friction) continue;
				const double Miss=R.Error(State,H,Predicted);
				const double Error=R.Bilateral || R.Impulse>R.Impact ? FMath::Abs(Miss) : Miss;
				Current=FMath::Max(Current,Error);
				Unsettled|=Error>R.ClosingRate(Model,H);
			}
			Lowest=FMath::Min(Lowest,Current);
			if (Forcing>0.)
			{
				++ResponsePasses;
				// The next Newton/secant product only needs a local direction.
				// No pose, power or impulse ledger is advanced on this path.
				if (!Pass) ProbeTarget=Forcing*Current;
				// A warm distributed patch only predicts an effort change.
				// Reuse the measured impulses, including sticking friction.
				// A full projection with the selected effort still follows.
				const bool WarmPatch=SameRows && Pass>=1 && Working.Num()>96 &&
					Working.ContainsByPredicate([&](int I){return Rows[I].Compliant();});
				if (WarmPatch || ((!Unsettled || Current<=ProbeTarget) && !Wake(true)) || Pass>=5) break;
				continue;
			}
			if (Pass+1==(1<<Level))
			{
				auto& P=Progress[Level++];
				const double Now=FPlatformTime::Seconds();
				P.Duration+=Now-StartSweep;
				StartSweep=Now;
				++P.Samples;
				P.Slower+=Current>LastError;
				P.Plateau+=Lowest>=.95*LastError;
				P.Near+=!Unsettled;
				P.Velocity+=Current;
				LastError=Lowest;
			}
			// Correct the finite drift inside the same impulse iteration. A
			// changed support RHS invalidates convergence, never the mass
			// factor or accumulated friction. Independent islands retain the
			// outer, joint endpoint check rather than sharing partial states.
			if (Surfaces && Pass<Last-2 && (!Unsettled || Pass==2 || Pass==7 || Pass==15 || Pass==31 || Pass==47 || Pass==59))
			{
				if ((*Surfaces)(Pass,Batch)) { Wake(Pass>=Last/2); Current=DBL_MAX; Unsettled=true; }
			}
			// A newly exposed row must be solved before comparing progress.
			const bool SameSet=Working.Num()==PriorCount && Current<DBL_MAX && PriorResidual<DBL_MAX;
			NoImprovement=SameSet && Current>=PriorResidual*.99999 ? NoImprovement+1 : 0;
			PriorResidual=Current;
			PriorCount=Working.Num();
			const bool Stalled=NoImprovement>=2;
			// The closing phase rechecks the entire island and the shear
			// disks. Do not first spend up to 64 iterations reproducing
			// the same pressure plateau on the provisional active set.
			if (Pass==0 && Surfaces && Working.Num()>96 && Unsettled &&
				Working.ContainsByPredicate([&](int I){return Rows[I].Compliant();}))
			{
				// On an unchanged loaded patch, the closing pass is already
				// the all-row solver. Send it the next iterate. Newly awake
				// rows get the ordinary additional relaxation first.
				Last=FMath::Min(Last,Pass+(Wake(true)?4:1));
			}
			// Close a remaining joint error in the dedicated joint pass.
			if (Unsettled && Current<=ContactRate && Pass<Last && Surfaces)
			{
				if (Wake(true)) continue;
				Last=Pass;
			}
			if (Unsettled && Pass<Last && (Stalled || Pass==0 || Pass==1 || Pass==3 || Pass==7 || Pass==15 || Pass==31 || Pass==55))
			{
				const double Start=FPlatformTime::Seconds();
				if (Stalled) {++StallCorrections;NoImprovement=0;}
				const bool Reduced=(Stalled || Pass==0 || Pass==3 || Pass==15 || Pass==31) && Projection::Condense(*this,Rows,Working);
				const auto LargeBefore=BlockOverflow;
				bool Improved=Reduced || Projection::Coupled(*this,State,H,Rows,Working);
				if (!Improved && BlockOverflow!=LargeBefore && (Pass==3 || (Pass==0 && Last==1)) &&
					Working.ContainsByPredicate([&](int I){return Rows[I].Compliant();}))
					Improved=Projection::PressureResponse(*this,State,H,Rows,Working);
				CorrectionSeconds+=FPlatformTime::Seconds()-Start;
				if (Stalled && !Improved)
				{
					if (Wake(true)) { PriorResidual=DBL_MAX;continue; }
					// Switch to the full cone/sign closure with all original
					// rows, including those omitted by rank reduction.
					Last=FMath::Min(Last,Pass+2);
				}
				if (Improved)
				{
					++CoupledSteps;
					Wake(Pass>=Last/2);
					continue;
				}
			}
			if (SameRows && Pass+2<Last && (Pass&3)==3)
			{
				if (Pass>=7 && Lowest>=PreviousBest*.95) Last=Pass+2;
				PreviousBest=Lowest;
			}
			if (!Unsettled && Pass<Last && Wake(Pass>=Last/2)) continue;
			if (!Unsettled || Pass==Last)
			{
				Unresolved+=Unsettled;
				if (Unsettled)
				{
					UnresolvedTiny+=Current<1.e-6;
					double Rigid=0.,Surface=0.,Locks=0.;
					for (int I:Batch)
					{
						const auto& R=Rows[I];
						if (R.Category==FRow::ECategory::Friction) continue;
						const double D=R.Error(State,H,Predicted);
						const double Gap=R.Bilateral || R.Impulse>R.Impact?FMath::Abs(D):D;
						if (R.Category==FRow::ECategory::Contact) Surface=FMath::Max(Surface,Gap);
						else if (R.Bilateral) Locks=FMath::Max(Locks,Gap);
						else Rigid=FMath::Max(Rigid,Gap);
					}
					MaxLimitAtPass=FMath::Max(MaxLimitAtPass,Rigid);
					MaxSupportAtPass=FMath::Max(MaxSupportAtPass,Surface);
					if (Rigid>=Current) ++LimitHigh;
					else if (Surface>=Current) ++ContactHigh;
					else if (Locks>=Current) ++LockHigh;
					else ++FrictionHigh;
				}
				if (Unsettled)
				{
					const double Entry=FPlatformTime::Seconds();
					if (!Projection::Finish(Model,*this,State,H,Rows,Batch,Predicted,Cancelled,Surfaces)) return false;
					EndStopSeconds+=FPlatformTime::Seconds()-Entry;
				}
				// The last cone and sign correction may have changed every
				// earlier velocity. Report the attained row residual here,
				// never a prior iteration's update length. Disk work and
				// the sliding residual are measured by the contact law.
				for (const int I:Batch)
				{
					const auto& R=Rows[I];
					if (R.Category==FRow::ECategory::Friction) continue;
					const double D=R.Error(State,H,Predicted);
					const double Error=R.Bilateral || R.Impulse>R.Impact ? FMath::Abs(D) : D;
					Residual=FMath::Max(Residual,Error);
					WithinResolution&=Error*H<R.Resolution(Model);
				}
				break;
			}
		}
	}
	if (Forcing>0.) return true;
	// Independent balance from the factorization A = L^T D L. This also sees any unaccounted velocity edit.
	TArray<double> Balance;
	if (!SupportedCholesky.IsEmpty())
	{
		SupportedBalance(Model,State,Predicted,Balance);
		for (int I=0;I<N;++I) Balance[I]-=Net[I]+H*Effort[I];
	}
	else if (ArticulatedActive)
	{
		TArray<double> Delta;
		Delta.SetNumUninitialized(N);
		for (int I=0;I<N;++I) Delta[I]=Predicted[I]-State.V[I];
		AppliedInertia(Model,Delta,Balance);
		for (int I=0;I<N;++I) Balance[I]-=Net[I]+H*Effort[I];
	}
	else
	{
		Balance.SetNumUninitialized(N);
		for (int I=0; I<N; ++I)
		{
			double Delta=Predicted[I]-State.V[I];
			for (int J:Model.Links[Model.Axes[I].Node].Path)
			{
				if (J>=I) break;
				Delta+=Mass[Model.Axes[I].Offset+Model.Axes[J].Depth]*(Predicted[J]-State.V[J]);
			}
			Balance[I]=Mass[Model.Axes[I].Offset+Model.Axes[I].Depth]*Delta;
		}
		for (int I=0; I<N; ++I)
		{
			for (int J:Model.Links[Model.Axes[I].Node].Path)
			{
				if (J>=I) break;
				Balance[J]+=Mass[Model.Axes[I].Offset+Model.Axes[J].Depth]*Balance[I];
			}
			Balance[I]-=Net[I]+H*Effort[I];
		}
	}
	if (!Elastic.IsEmpty() || !Sheet.Terms.IsEmpty())
	{
		TArray<double> DV;
		DV.SetNumUninitialized(N);
		for (int I=0;I<N;++I) DV[I]=Predicted[I]-State.V[I];
		AddElastic(Model,DV,Balance);
	}
	for (const auto& Row:Rows)
	{
		if (Row.Category==FRow::ECategory::Contact)
		{
			PeakAppliedNormal=FMath::Max(PeakAppliedNormal,Row.Impulse);
			PeakNewContact=FMath::Max(PeakNewContact,Row.Impulse-Row.Seed);
		}
		for (auto Entry:Row.J) Balance[Entry.Column]-=Entry.Value*Row.Impulse;
	}
	for (auto E:BoundaryTerms)
	{
		Balance[E.I]+=E.Value*(Predicted[E.J]-State.V[E.J]);
		if (E.I!=E.J) Balance[E.J]+=E.Value*(Predicted[E.I]-State.V[E.I]);
	}
	// Back-substitute the anchor impulses from the full balance.
	// This also includes reactions generated by friction and curved
	// limits on the constrained chain.
	for (int I=Anchors.Num()-1;I>=0;--I)
	{
		const auto& A=Anchors[I];
		auto& Row=Rows[A.Row];
		for (int K=0;K<N;++K) Row.Impulse+=Balance[K]*A.Direction[K];
		for (auto E:A.J) Balance[E.Column]-=Row.Impulse*E.Value;
	}
	if (DrivenAxes.Num())
		for (auto& Row:Rows) if (Row.Category==FRow::ECategory::Retained)
		{
			const int J=Row.J[0].Column;
			Row.Impulse=Balance[J];
			Balance[J]=0.;
		}
	MomentumError=0.;
	for (int I=0; I<N; ++I)
	{
		MomentumError=FMath::Max(MomentumError,FMath::Abs(Balance[I]));
		if (!FMath::IsFinite(Predicted[I]) || !FMath::IsFinite(State.Q[I]+H*Predicted[I])) return false;
	}
	Drift(Model,State,Predicted,H);
	State.V=Predicted;
	return IntegrateCentroids(Model,State,Rows);
}
}
