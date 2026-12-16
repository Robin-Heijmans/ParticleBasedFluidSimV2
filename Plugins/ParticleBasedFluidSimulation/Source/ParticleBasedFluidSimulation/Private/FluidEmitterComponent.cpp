#include "FluidEmitterComponent.h"
#include "FluidGPUSettings.h"
#include "FluidBoundingVolume.h"

#include "Components/BoxComponent.h"
#include "Components/ArrowComponent.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "UObject/UObjectIterator.h"

namespace
{
	// Registered emitter components (game thread). Weak: a component destroyed without unregistering is skipped.
	TArray<TWeakObjectPtr<UFluidEmitterComponent>> GRegisteredEmitters;

	const FColor EmitterHelperColor(40, 220, 120);
	// B-051: helper colour while Clamp To Volume moves the nozzle, and when there is no volume to feed.
	const FColor EmitterClampedColor(255, 140, 0);
	const FColor EmitterNoVolumeColor(128, 128, 128);

	bool IsUsableEmitterTarget(const UFluidBoundingVolumeComponent* Volume, const UWorld* World)
	{
		return IsValid(Volume) && !Volume->IsTemplate() && Volume->IsRegistered() && Volume->GetWorld() == World && Volume->Bounds;
	}

	// World distance from Point to the volume's simulation box (0 inside).
	double EmitterDistanceToVolume(const UFluidBoundingVolumeComponent* Volume, const FVector& Point)
	{
		const FTransform& BoundsTransform = Volume->Bounds->GetComponentTransform();
		const FVector Extent = Volume->Bounds->GetUnscaledBoxExtent();
		const FVector Local = BoundsTransform.InverseTransformPosition(Point);
		const FVector Clamped = Local.BoundToBox(-Extent, Extent);
		if (Clamped.Equals(Local, 1.e-4)) return 0.0;
		return FVector::Dist(BoundsTransform.TransformPosition(Clamped), Point);
	}

	// Half the size of the volume's box in the world (largest axis): how far outside an emitter may be and still feed it.
	double VolumeReach(const UFluidBoundingVolumeComponent* Volume)
	{
		return (Volume->Bounds->GetUnscaledBoxExtent() * Volume->Bounds->GetComponentTransform().GetScale3D().GetAbs()).GetMax();
	}
}

const TArray<TWeakObjectPtr<UFluidEmitterComponent>>& UFluidEmitterComponent::GetRegisteredEmitters()
{
	check(IsInGameThread());
	return GRegisteredEmitters;
}

UFluidEmitterComponent::UFluidEmitterComponent()
{
	// Only ticks to keep the editor helper shapes in sync with Blueprint changes (cheap compare).
	PrimaryComponentTick.bCanEverTick = true;
	// B-051: also in the editor, so the clamped-nozzle helper follows while the emitter or its volume is dragged.
	bTickInEditor = true;
	bAutoActivate = true;

	NozzleShape = CreateDefaultSubobject<UBoxComponent>(TEXT("NozzleShape"));
	NozzleShape->SetupAttachment(this);
	NozzleShape->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	NozzleShape->SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
	NozzleShape->SetGenerateOverlapEvents(false);
	NozzleShape->SetCanEverAffectNavigation(false);
	NozzleShape->SetHiddenInGame(true);
	NozzleShape->bIsEditorOnly = true;
	NozzleShape->ShapeColor = EmitterHelperColor;

	DirectionArrow = CreateDefaultSubobject<UArrowComponent>(TEXT("DirectionArrow"));
	DirectionArrow->SetupAttachment(this);
	DirectionArrow->SetHiddenInGame(true);
	DirectionArrow->bIsEditorOnly = true;
	DirectionArrow->ArrowColor = EmitterHelperColor;
}

void UFluidEmitterComponent::FixSubobjectAttachment(USceneComponent* Child)
{
	// Same fix as UExternalForceComponent: keep the helpers attached to this instance, not a Blueprint template.
	// B-059: never attach a helper we do not own (e.g. the class default object's): the CDO would keep the level alive.
	if (IsTemplate() || !Child || Child->GetOuter() != this || Child->IsTemplate() || Child->GetAttachParent() == this) return;
	if (Child->IsRegistered())
	{
		Child->AttachToComponent(this, FAttachmentTransformRules::KeepRelativeTransform);
	}
	else
	{
		Child->SetupAttachment(this);
	}
}

void UFluidEmitterComponent::OnRegister()
{
	// B-059: a Blueprint template can pass on pointers to the CDO's helpers; use our own subobjects.
	if (NozzleShape && NozzleShape->GetOuter() != this) NozzleShape = FindObjectFast<UBoxComponent>(this, TEXT("NozzleShape"));
	if (DirectionArrow && DirectionArrow->GetOuter() != this) DirectionArrow = FindObjectFast<UArrowComponent>(this, TEXT("DirectionArrow"));
	FixSubobjectAttachment(NozzleShape);
	FixSubobjectAttachment(DirectionArrow);
	Super::OnRegister();
	if (!IsTemplate())
	{
		GRegisteredEmitters.AddUnique(this);
	}
	UpdateVisualization();
}

void UFluidEmitterComponent::OnUnregister()
{
	GRegisteredEmitters.RemoveAll([this](const TWeakObjectPtr<UFluidEmitterComponent>& Ptr) { return !Ptr.IsValid() || Ptr.Get() == this; });
	Super::OnUnregister();
}

void UFluidEmitterComponent::BeginPlay()
{
	Super::BeginPlay();
	if (const UWorld* World = GetWorld())
	{
		StartTime = World->GetTimeSeconds();
	}
}

void UFluidEmitterComponent::Restart()
{
	bEnabled = true;
	++RestartCounter;
	if (const UWorld* World = GetWorld())
	{
		StartTime = World->GetTimeSeconds();
	}
}

void UFluidEmitterComponent::SetEmitterEnabled(bool bNewEnabled)
{
	bEnabled = bNewEnabled;
}

bool UFluidEmitterComponent::IsEmitting() const
{
	if (!bEnabled || !IsActive()) return false;
	if (Placement == EFluidEmitterPlacement::Nozzle && Rate <= 0.f) return false;
	if (Duration > 0.f)
	{
		const UWorld* World = GetWorld();
		if (World && World->GetTimeSeconds() - StartTime >= Duration) return false;
	}
	return true;
}

UFluidBoundingVolumeComponent* UFluidEmitterComponent::GetTargetVolume() const
{
	if (!bClampToVolume || Placement != EFluidEmitterPlacement::Nozzle || IsTemplate()) return nullptr;
	// Once per frame: every volume asks (GPU and CPU gathers), and they must all get the same answer.
	if (CachedTargetFrame != GFrameCounter)
	{
		CachedTargetVolume = FindTargetVolume();
		CachedTargetFrame = GFrameCounter;
	}
	return CachedTargetVolume.Get();
}

UFluidBoundingVolumeComponent* UFluidEmitterComponent::FindTargetVolume() const
{
	const UWorld* World = GetWorld();
	if (!World || !IsRegistered()) return nullptr;
	const FVector Location = GetComponentLocation();

	// 1. The volume whose box contains the nozzle centre (keep the last one while still inside it, so overlapping volumes
	//    do not flip).
	UFluidBoundingVolumeComponent* Last = CachedTargetVolume.Get();
	if (IsUsableEmitterTarget(Last, World) && EmitterDistanceToVolume(Last, Location) == 0.0) return Last;
	TArray<UFluidBoundingVolumeComponent*, TInlineAllocator<8>> Volumes;
	for (TObjectIterator<UFluidBoundingVolumeComponent> It; It; ++It)
	{
		UFluidBoundingVolumeComponent* Volume = *It;
		if (!IsUsableEmitterTarget(Volume, World)) continue;
		if (EmitterDistanceToVolume(Volume, Location) == 0.0) return Volume;
		Volumes.Add(Volume);
	}

	// 2. The volume this emitter belongs to: an attach parent, or a volume on the same actor (any distance).
	for (USceneComponent* Parent = GetAttachParent(); Parent; Parent = Parent->GetAttachParent())
	{
		if (UFluidBoundingVolumeComponent* Volume = Cast<UFluidBoundingVolumeComponent>(Parent))
		{
			if (IsUsableEmitterTarget(Volume, World)) return Volume;
		}
	}
	if (const AActor* Owner = GetOwner())
	{
		UFluidBoundingVolumeComponent* Volume = Owner->FindComponentByClass<UFluidBoundingVolumeComponent>();
		if (IsUsableEmitterTarget(Volume, World)) return Volume;
	}

	// 3. The nearest volume, if the emitter is at most half that volume's size outside it (the last one wins a tie).
	UFluidBoundingVolumeComponent* Best = nullptr;
	double BestDistance = TNumericLimits<double>::Max();
	for (UFluidBoundingVolumeComponent* Volume : Volumes)
	{
		const double Distance = EmitterDistanceToVolume(Volume, Location);
		if (Distance > VolumeReach(Volume)) continue;
		if (Distance < BestDistance || (Distance == BestDistance && Volume == Last))
		{
			BestDistance = Distance;
			Best = Volume;
		}
	}
	return Best;
}

bool UFluidEmitterComponent::IsNozzleClamped() const
{
	const UFluidBoundingVolumeComponent* Volume = GetTargetVolume();
	FFluidLocalNozzle Nozzle;
	return Volume && Volume->GetLocalNozzle(this, Nozzle) && Nozzle.bClamped;
}

void UFluidEmitterComponent::UpdateVisualization()
{
	const FVector2D HalfSize = Shape == EFluidEmitterShape::Disc ? FVector2D(Radius, Radius) : NozzleExtent;
	// Volume Face: the nozzle helpers mean nothing (the volume's face is the nozzle).
	const bool bNozzle = Placement == EFluidEmitterPlacement::Nozzle;

	// B-051: draw the nozzle where it really emits. Clamped: moved (and shrunk / turned) into the volume, orange. No volume
	// to feed: grey. Otherwise at the component, green.
	FVector HelperLocation = FVector::ZeroVector;
	FRotator ArrowRotation = FRotator::ZeroRotator;
	double Shrink = 1.0;
	FColor Color = EmitterHelperColor;
	if (bNozzle && bClampToVolume && !IsTemplate() && IsRegistered())
	{
		CachedTargetFrame = MAX_uint64; // fresh answer (the transform may have changed this frame)
		const UFluidBoundingVolumeComponent* Volume = GetTargetVolume();
		FFluidLocalNozzle Nozzle;
		if (!Volume)
		{
			Color = EmitterNoVolumeColor;
		}
		else if (Volume->GetLocalNozzle(this, Nozzle) && Nozzle.bClamped)
		{
			Color = EmitterClampedColor;
			const FTransform& BoundsTransform = Volume->Bounds->GetComponentTransform();
			const FTransform& Transform = GetComponentTransform();
			HelperLocation = Transform.InverseTransformPosition(BoundsTransform.TransformPosition(Nozzle.Origin));
			const FVector WorldDirection = BoundsTransform.TransformVectorNoScale(Nozzle.Direction);
			ArrowRotation = Transform.InverseTransformVectorNoScale(WorldDirection).Rotation();
			Shrink = Nozzle.Shrink;
		}
	}

	if (NozzleShape)
	{
		// Thin box across the arrow (a disc is drawn as the square around it).
		const FVector Extent(0.5, FMath::Max(HalfSize.X * Shrink, 0.01), FMath::Max(HalfSize.Y * Shrink, 0.01));
		if (!NozzleShape->GetUnscaledBoxExtent().Equals(Extent, 1.e-3))
		{
			NozzleShape->SetBoxExtent(Extent, false);
		}
		if (NozzleShape->IsVisible() != bNozzle)
		{
			NozzleShape->SetVisibility(bNozzle);
		}
		// Only moved: the nozzle plane is not turned by the clamp (only the stream direction may be mirrored, see the arrow).
		if (!NozzleShape->GetRelativeLocation().Equals(HelperLocation, 1.e-3))
		{
			NozzleShape->SetRelativeLocation(HelperLocation);
		}
		if (NozzleShape->ShapeColor != Color)
		{
			NozzleShape->ShapeColor = Color;
			NozzleShape->MarkRenderStateDirty();
		}
	}
	if (DirectionArrow)
	{
		const float Length = FMath::Clamp(Speed * 0.5f, 20.f, 200.f);
		bool bDirty = false;
		if (DirectionArrow->IsVisible() != bNozzle)
		{
			DirectionArrow->SetVisibility(bNozzle);
		}
		if (!DirectionArrow->GetRelativeLocation().Equals(HelperLocation, 1.e-3) || !DirectionArrow->GetRelativeRotation().Equals(ArrowRotation, 1.e-3))
		{
			DirectionArrow->SetRelativeLocationAndRotation(HelperLocation, ArrowRotation);
		}
		if (DirectionArrow->ArrowLength != Length) { DirectionArrow->ArrowLength = Length; bDirty = true; }
		if (DirectionArrow->ArrowColor != Color) { DirectionArrow->ArrowColor = Color; bDirty = true; }
		if (bDirty) DirectionArrow->MarkRenderStateDirty();
	}
}

void UFluidEmitterComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	// Helper shapes in step with Blueprint changes and (B-051) with the clamped nozzle while the emitter or its volume
	// moves. Only changed values touch the components.
	if (NozzleShape || DirectionArrow)
	{
		UpdateVisualization();
	}
}

#if WITH_EDITOR
void UFluidEmitterComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	UpdateVisualization();
}
#endif

// ---------
// Emission schedule (B-039), shared by both solvers. See FFluidEmitterGPU for the model.
// ---------
namespace
{
	// R2 low-discrepancy sequence constants (plastic number): phases of neighbouring lattice points are far apart, so every
	// step's new particles are spread over the whole nozzle and the stream grows evenly.
	constexpr double FluidPhaseA1 = 0.7548776662466927;
	constexpr double FluidPhaseA2 = 0.5698402909980532;

	struct FEmitterLatticeRange
	{
		uint32 First = 0, Count = 0;            // disc: points [First, First + Count)
		uint32 Col0 = 0, Cols = 0, Row0 = 0, Rows = 0; // grids: active columns / rows
		uint32 Num() const { return Cols > 0 ? Cols * Rows : Count; }
	};

	// Part of the lattice that emits at flow level Level (0..1): an area of about Level times the full nozzle.
	FEmitterLatticeRange ActiveLattice(const FFluidEmitterGPU& E, float Level)
	{
		FEmitterLatticeRange R;
		if (Level <= 0.f || E.PointCount == 0) return R;
		if (E.Shape == EFluidEmitterShapeGPU::Disc)
		{
			// The first k sunflower points fill the inner disc of area k / N.
			R.Count = FMath::Clamp<uint32>(static_cast<uint32>(FMath::CeilToInt(Level * float(E.PointCount) - 1e-4f)), 1u, E.PointCount);
			return R;
		}
		const uint32 GX = FMath::Max(E.GridX, 1u), GY = FMath::Max(E.GridY, 1u);
		if (E.Shape == EFluidEmitterShapeGPU::FaceBottom)
		{
			// Side face inflow: the water level drops (rows from the bottom), the width stays.
			R.Cols = GX;
			R.Rows = FMath::Clamp<uint32>(static_cast<uint32>(FMath::CeilToInt(Level * float(GY) - 1e-4f)), 1u, GY);
			return R;
		}
		const float Side = FMath::Sqrt(Level);
		R.Cols = FMath::Clamp<uint32>(static_cast<uint32>(FMath::RoundToInt(Side * float(GX))), 1u, GX);
		R.Rows = FMath::Clamp<uint32>(static_cast<uint32>(FMath::RoundToInt(Side * float(GY))), 1u, GY);
		R.Col0 = (GX - R.Cols) / 2;
		R.Row0 = (GY - R.Rows) / 2;
		return R;
	}

	// Cross-section coordinates (unit disc / unit square) and phase (0..1) of lattice point Index of range R.
	void LatticePoint(const FFluidEmitterGPU& E, const FEmitterLatticeRange& R, uint32 Index, float& X, float& Y, double& Phase)
	{
		if (R.Cols == 0)
		{
			// Disc: sunflower (Vogel) spiral, evenly spaced points in the unit disc.
			const uint32 P = R.First + Index;
			const float Radius = FMath::Sqrt((float(P) + 0.5f) / float(E.PointCount));
			const float Angle = float(P) * 2.39996323f; // golden angle
			X = Radius * FMath::Cos(Angle);
			Y = Radius * FMath::Sin(Angle);
			Phase = FMath::Frac(double(P) * FluidPhaseA1 + 0.5);
			return;
		}
		const uint32 Col = R.Col0 + Index % R.Cols;
		const uint32 Row = R.Row0 + Index / R.Cols;
		X = (float(Col) + 0.5f) / float(FMath::Max(E.GridX, 1u)) * 2.f - 1.f;
		Y = (float(Row) + 0.5f) / float(FMath::Max(E.GridY, 1u)) * 2.f - 1.f;
		Phase = FMath::Frac(double(Col) * FluidPhaseA1 + double(Row) * FluidPhaseA2 + 0.5);
	}
}

void FluidScheduleEmitters(const TArray<FFluidEmitterGPU>& Emitters, TMap<uint32, FFluidEmitterState>& States,
	uint32 NumSteps, uint32 MaxPerStep, int64 FreeRoom, const FVector3f& LocalExtent, float Inset, FFluidSpawnBatch& Out)
{
	Out.Reset();
	const uint32 Steps = FMath::Min(NumSteps, FluidMaxSubstepsLimit);
	if (Emitters.IsEmpty() || Steps == 0) return;
	const double Dt = FluidFixedTimeStep;

	// Pool nearly full: fading emitters fade out early enough that the pool fills smoothly instead of the stream being cut
	// off at the cap. The room they need = what they spawn while fading out (rate * fade time / 2, the area shrinks
	// linearly) plus a margin for this frame and for the GPU count being read back a few frames late.
	double FadeRoom = 0.0;
	for (const FFluidEmitterGPU& E : Emitters)
	{
		if (E.bEmitting && E.FadeOutTime > 0.f)
		{
			FadeRoom += double(E.Rate()) * (0.5 * E.FadeOutTime + 0.1 + Steps * Dt);
		}
	}
	// B-054: the flow follows the room left instead of switching off below FadeRoom. Switched off, a full river never
	// restarted: a thick liquid (or a calm pool) stops flowing out through its open face as soon as the inflow stops
	// pushing, so the room never grew past FadeRoom again. Now the flow level is capped at FreeRoom / FadeRoom: the stream
	// thins out as the pool fills, keeps a trickle while there is any room (which keeps a river moving and its outflow
	// freeing slots), and is back at full flow once a sink or open face has freed FadeRoom slots.
	const float RoomLevel = FadeRoom > 0.0 ? float(FMath::Clamp(double(FreeRoom) / FadeRoom, 0.0, 1.0)) : 1.f;

	const FVector3f BoxMin = -LocalExtent + FVector3f(Inset);
	const FVector3f BoxMax = LocalExtent - FVector3f(Inset);
	for (uint32 Step = 0; Step < Steps; Step++)
	{
		Out.StepStart[Step] = static_cast<uint32>(Out.Particles.Num());
		uint32 StepTotal = 0;
		for (const FFluidEmitterGPU& E : Emitters)
		{
			FFluidEmitterState& State = States.FindOrAdd(E.Id);
			if (State.RestartCounter != E.RestartCounter)
			{
				State = FFluidEmitterState();
				State.RestartCounter = E.RestartCounter;
			}
			const float Rate = E.Rate();
			// Flow level: towards 1 while emitting, towards 0 when stopped, at the end of Stop After Particles (started
			// early enough that the fade ends there) and while the pool is nearly full.
			bool bOn = E.bEmitting && Rate > 0.f;
			if (bOn && E.MaxCount > 0)
			{
				const double Lead = double(Rate) * 0.5 * E.FadeOutTime;
				bOn = double(State.Emitted) + Lead < double(E.MaxCount);
			}
			// Target flow level: full while on, capped by the room left (fading emitters only, see RoomLevel), 0 when off.
			const float Target = bOn ? (E.FadeOutTime > 0.f ? RoomLevel : 1.f) : 0.f;
			const bool bRise = Target > State.Level;
			const float FadeTime = bRise ? E.FadeInTime : E.FadeOutTime;
			State.Level = FadeTime > 0.f
				? (bRise ? FMath::Min(State.Level + float(Dt) / FadeTime, Target) : FMath::Max(State.Level - float(Dt) / FadeTime, Target))
				: Target;
			if (E.Period <= 0.f || State.Level <= 0.f)
			{
				// Off: nothing to spawn. The clock restarts with the next emission (no burst of saved-up particles).
				continue;
			}
			const double Cycle0 = State.Cycle;
			const double Cycle1 = Cycle0 + Dt / double(E.Period);
			State.Cycle = Cycle1;
			// Keep the clock small (precision): every point's phase pattern repeats every whole cycle.
			if (State.Cycle > 1.0e6) State.Cycle -= 1.0e6;

			const FEmitterLatticeRange Range = ActiveLattice(E, State.Level);
			const uint32 NumPoints = Range.Num();
			const FVector3f UDir = E.AxisU.GetSafeNormal();
			const FVector3f VDir = E.AxisV.GetSafeNormal();
			const uint32 Seed = FluidHashU32(E.Id);
			for (uint32 Index = 0; Index < NumPoints; Index++)
			{
				float X, Y;
				double Phase;
				LatticePoint(E, Range, Index, X, Y, Phase);
				// Emission times (in cycles) c + Phase within (Cycle0, Cycle1].
				for (double C = FMath::FloorToDouble(Cycle0 - Phase) + 1.0; C + Phase <= Cycle1; C += 1.0)
				{
					if (E.MaxCount > 0 && State.Emitted >= E.MaxCount) break;
					if (StepTotal >= MaxPerStep) break;
					// Time since this particle left the nozzle, at the end of the step.
					const float Travel = float((Cycle1 - (C + Phase)) * double(E.Period));
					FFluidSpawnParticle& P = Out.Particles.AddDefaulted_GetRef();
					P.Position = E.OriginLocal + E.AxisU * X + E.AxisV * Y + E.Direction * (E.ExitSpeed * Travel);
					P.Position = FVector3f(FMath::Clamp(P.Position.X, BoxMin.X, BoxMax.X), FMath::Clamp(P.Position.Y, BoxMin.Y, BoxMax.Y),
						FMath::Clamp(P.Position.Z, BoxMin.Z, BoxMax.Z));
					// Velocity: ExitSpeed along the stream, +- SpeedJitter, sideways up to SpreadTan (random point in the unit disc).
					FVector3f Velocity = E.Direction * E.ExitSpeed;
					if (E.SpeedJitter > 0.f || E.SpreadTan > 0.f)
					{
						const uint32 H1 = FluidHashU32(static_cast<uint32>(State.Emitted) ^ Seed);
						const uint32 H2 = FluidHashU32(H1);
						const float R1 = float(H1 & 0xFFFFu) * (1.f / 65535.f);
						const float R2 = float(H1 >> 16) * (1.f / 65535.f);
						const float R3 = float(H2 & 0xFFFFu) * (1.f / 65535.f);
						const float SideRadius = FMath::Sqrt(R1) * E.SpreadTan * E.ExitSpeed;
						const float SideAngle = 2.f * UE_PI * R2;
						Velocity = E.Direction * (E.ExitSpeed * (1.f + E.SpeedJitter * (2.f * R3 - 1.f)))
							+ (UDir * FMath::Cos(SideAngle) + VDir * FMath::Sin(SideAngle)) * SideRadius;
					}
					P.Velocity = Velocity;
					State.Emitted++;
					StepTotal++;
				}
			}
		}
	}
	Out.StepStart[Steps] = static_cast<uint32>(Out.Particles.Num());
	for (uint32 Step = Steps + 1; Step <= FluidMaxSubstepsLimit; Step++) Out.StepStart[Step] = Out.StepStart[Steps];
}
