#include "WC_Railgun.h"
#include "TimerManager.h"
#include "Logging/StructuredLog.h"
#include "Async/Async.h"

DEFINE_LOG_CATEGORY(WasteCannon_Log);
#pragma optimize("", off)

AWC_Railgun::AWC_Railgun()
{
	this->StorageInventoryComponent = CreateDefaultSubobject<UFGInventoryComponent>(TEXT("StorageInventory"));
	this->MissileInventoryComponent = CreateDefaultSubobject<UFGInventoryComponent>(TEXT("MissileInventory"));
	this->MinTilt = 25;
	this->MaxTilt = 81;
	this->RotationSpeed = 10;
	this->animationState = ERailgunState::IDLE;
}

void AWC_Railgun::BeginPlay()
{
	Super::BeginPlay();

	if (HasAuthority() && GetWorld())
	{
		if (StorageInventoryComponent)
		{
			StorageInventoryComponent->SetReplicationRelevancyOwner(this);
			StorageInventoryComponent->SetLocked(false);
			StorageInventoryComponent->Resize(24);
			//StorageInventoryComponent->AddArbitrarySlotSize(0, 20);
		}
		if (MissileInventoryComponent)
		{
			MissileInventoryComponent->SetReplicationRelevancyOwner(this);
			MissileInventoryComponent->SetLocked(false);
			MissileInventoryComponent->Resize(24);
			//StorageInventoryComponent->AddArbitrarySlotSize(0, 20);
		}

		InputConnections.Empty();
		FOR_EACH_FACTORY_INLINE_COMPONENTS(Connection)
		{
			if (Connection && Connection->GetDirection() == EFactoryConnectionDirection::FCD_INPUT)
			{
				InputConnections.Add(Connection);
				Connection->SetInventory(StorageInventoryComponent);
				Connection->SetInventoryAccessIndex(0);
			}
		}
	}
}

void AWC_Railgun::Factory_Tick(float dt)
{
	Super::Factory_Tick(dt);
	if (HasAuthority())
	{
		if (HasPower())
		{
			for (UFGFactoryConnectionComponent* Connection : InputConnections)
			{
				if (!Connection || !Connection->IsConnected())
				{
					continue;
				}

				if (!GetStorageInventory() || GetStorageInventory()->IsLocked())
				{
					continue;
				}

				float Offset;
				FInventoryItem Item;
				while (Connection->Factory_GrabOutput(Item, Offset)) {
					GetStorageInventory()->AddItem(Item);
				}
			}
		}
		Railgun_TickState(dt);
	}
	if (HasPower()) Railgun_TickAim(dt);
}

void AWC_Railgun::Railgun_TickState(float dt)
{
	if (animationState == ERailgunState::RESETTING)
	{
		StateTime = FMath::Clamp(StateTime + (dt / ResettingSeconds), .0f, 1.f);
		if (StateTime >= 1.f)
		{
			ToIdle();
		}
		return;
	}

	if (!HasPower())
	{
		return;
	}

	switch (animationState)
	{
	case ERailgunState::IDLE:

		StateTime = FMath::Clamp(StateTime + (dt / IdleSeconds), .0f, 1.f);
		if (StateTime >= 1.f && StorageInventoryComponent->GetNumItems(nullptr) >= ShootWasteThreshold)
		{
			ToLoading();
		}
		break;

	case ERailgunState::LOADING:
		StateTime = FMath::Clamp(StateTime + (dt / LoadingSeconds), .0f, 1.f);
		if (StateTime >= 1.f)
		{
			ToAiming();
		}
		break;

	default:
		break;
	}
}

void AWC_Railgun::Railgun_TickAim(float dt)
{
	if (animationState == ERailgunState::RESETTING) return;

	FVector2D DesiredDirection = IdleAimDirection;
	aimForShoot = false;

	if (animationState == ERailgunState::AIMING)
	{
		aimForShoot = TryGetWorldTargetAimDirection(DesiredDirection);
	}

	AimToDirection(DesiredDirection);

	if (!HasAuthority()) return;

	this->towerMovement.current = FMath::FInterpConstantTo(this->towerMovement.current, this->towerMovement.target, dt, this->RotationSpeed);
	this->barrelMovement.current = FMath::FInterpConstantTo(this->barrelMovement.current, this->barrelMovement.target, dt, this->RotationSpeed);

	if (FMath::IsNearlyEqual(towerMovement.current, towerMovement.target, precisionThreshold) &&
		FMath::IsNearlyEqual(barrelMovement.current, barrelMovement.target, precisionThreshold))
	{
		if (isMoving)
		{
			SetAimDirectionDirect(FVector2D(towerMovement.target, barrelMovement.target));
			isMoving = false;
			OnStopMoving();
			AsyncTask(ENamedThreads::GameThread, [this]()
				{
					this->MovementComplete();
				});
		}
	}
	else if (animationState == ERailgunState::AIMING && aimForShoot) 
	{
		isMoving = true;
		OnStartMoving();
	}
}

void AWC_Railgun::ToLoading()
{
	TArray<FInventoryStack> stacks;
	StorageInventoryComponent->GetInventoryStacks(stacks);
	MissileInventoryComponent->AddStacks(stacks);
	StorageInventoryComponent->Empty();
	StateTime = .0f;
	animationState = ERailgunState::LOADING;
	isMoving = false;
	OnStopMoving();
	OnLoading();
}

void AWC_Railgun::ToAiming()
{
	animationState = ERailgunState::AIMING;
	isMoving = true;
	OnStartMoving();
	
}

void AWC_Railgun::MovementComplete()
{
	if (!HasAuthority() || animationState != ERailgunState::AIMING || !aimForShoot || !CanSeeSun())
	{
		return;
	}

	StateTime = 0.f;
	animationState = ERailgunState::RESETTING;

	OnShoot(GetActorTransform());
	netSig_Shooted(GetActorLocation());
	RemoveAllWasteItems();
}

void AWC_Railgun::ToIdle()
{
	StateTime = 0.f;
	animationState = ERailgunState::IDLE;
	isMoving = true;
	OnStartMoving();
	netSig_Finished();
}

bool AWC_Railgun::ShouldSave_Implementation() const
{
	return true;
}

void AWC_Railgun::UpdateAimDirection(const FVector2D& direction)
{
	FVector2D DesiredDirection = direction;
	DesiredDirection.X = FMath::UnwindDegrees(DesiredDirection.X);
	DesiredDirection.Y = FMath::Clamp(DesiredDirection.Y, MinTilt, MaxTilt);

	towerMovement.target = DesiredDirection.X;
	barrelMovement.target = DesiredDirection.Y;

	towerMovement.start = towerMovement.current;
	barrelMovement.start = barrelMovement.current;

	if (this->towerMovement.start + 180 < this->towerMovement.target) this->towerMovement.start += 360;
	if (this->towerMovement.start - 180 > this->towerMovement.target) this->towerMovement.start -= 360;
	this->towerMovement.current = this->towerMovement.start;
}

void AWC_Railgun::SetAimDirectionDirect(const FVector2D & direction)
{
	FVector2D DesiredDirection = direction;
	DesiredDirection.X = FMath::UnwindDegrees(DesiredDirection.X);
	DesiredDirection.Y = FMath::Clamp(DesiredDirection.Y, MinTilt, MaxTilt);

	this->towerMovement.start = direction.X;
	this->barrelMovement.start = direction.Y;
	this->towerMovement.target = direction.X;
	this->barrelMovement.target = direction.Y;
	this->towerMovement.current = direction.X;
	this->barrelMovement.current = direction.Y;
}

FVector2D AWC_Railgun::GetAimDirection()
{
	return FVector2D(this->towerMovement.current, this->barrelMovement.current);
}

FRotator AWC_Railgun::GetAimRotation()
{
	return FRotator(this->towerMovement.current, this->barrelMovement.current, 0);
}

void AWC_Railgun::AimToDirection(const FVector2D & direction)
{
	UpdateAimDirection(direction);
}

bool AWC_Railgun::TryGetWorldTargetAimDirection(FVector2D& OutDirection)
{
	const FVector Origin = GetActorLocation();
	FVector ToTarget = AimTargetWorldLocation - Origin;
	const float DistSq = ToTarget.SizeSquared();
	if (DistSq < KINDA_SMALL_NUMBER)
	{
		return false;
	}

	// Unit direction to target in actor space (+X forward, +Y right, +Z up).
	const FVector LocalDir = GetActorTransform().InverseTransformVectorNoScale(ToTarget.GetSafeNormal());

	const float TowerDeg = FMath::UnwindDegrees(FMath::RadiansToDegrees(FMath::Atan2(LocalDir.Y, LocalDir.X)));
	float BarrelDeg = FMath::RadiansToDegrees(FMath::Atan2(LocalDir.Z,
		FMath::Sqrt(FMath::Square(LocalDir.X) + FMath::Square(LocalDir.Y))));

	if (bClampWorldTargetBarrelToTiltLimits) 
	{
		//UE_LOGFMT(WasteCannon_Log, Display, "Try aiming the sun. Tilt: {0}", BarrelDeg);
		const bool bWithinTilt = (BarrelDeg >= MinTilt && BarrelDeg <= MaxTilt);
		if (!bWithinTilt)
		{
			return false;
		}
	}

	OutDirection = FVector2D(TowerDeg, BarrelDeg);
	return true;
}

void AWC_Railgun::RemoveAllWasteItems()
{
	if (!MissileInventoryComponent)
	{
		return;
	}
	MissileInventoryComponent->Empty();
}

#pragma optimize("", on)