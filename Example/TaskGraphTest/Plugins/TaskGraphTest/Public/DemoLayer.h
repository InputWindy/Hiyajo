/// @file
/// @brief THE APPLICATION LAYER -- what a Maho developer writes, and nothing else.
///
/// This file has no test code in it: it is one layer's contract (a task), one class that implements it, and the
/// declaration of what that implementation touches. Read it top to bottom -- it is the whole story:
///
///   1. `MAHO_DECLARE_TASK`      the INTERFACE: one pure virtual per call shape
///   2. a class that inherits it  "I can run this task", checked by the compiler per shape
///   3. `MAHO_PROPERTY`           the MEMORY: storage private, `Get()`/`Set()` only, metadata included
///   4. `MAHO_DECLARE_TASK_BINDING` what that implementation touches on that shape, next to the code it
///      describes
///
/// What is NOT here, on purpose: no key, no edge, no thread, no frame number, no buffer, no submit. Those belong
/// to the layer's frame (`Core/Task/Binding.h`), and they are the same for every task of every layer.
#pragma once


#include <Core/Task/AccessDerivation.h>
#include <Core/Task/Task.h>
#include <Core/Task/TaskDeclaration.h>
#include <Core/Task/Binding.h>

namespace Maho
{
namespace DemoLayer
{

// ── (1) the interface: a task FOR one method, one declaration per call shape ─────────────────────────────
//
// `Tick`/`Swarm` is the METHOD; `ISwarm` is the type the method's implementations inherit. Each shape below
// becomes one pure virtual (`void Swarm(float)`, `void Swarm(float, int)`), so an owner that inherits this and
// forgets one stays abstract -- the compiler is what enforces "implement the whole interface".
MAHO_BEGIN_DECLARE_TASK(Swarm)
	MAHO_DECLARE_TASK_METHOD_OVERRIDE(Swarm, (float));
	MAHO_DECLARE_TASK_METHOD_OVERRIDE(Swarm, (float, int));
MAHO_END_DECLARE_TASK(Swarm)

// ── (2) the implementation ───────────────────────────────────────────────────────────────────────────────
//
/// One light. Inheriting `ISwarm` is the statement; the two `override`s are the compiler checking it.
///
/// Every field that a declaration may order is NAMED with `MAHO_FIELD` (name + storage, nothing else). `Steps` is
/// not named at all: a test counter, deliberately outside the conflict model.
struct FLight : ISwarm
{
	MAHO_FIELD(float, Position);
	MAHO_FIELD(float, Velocity);
	MAHO_FIELD(float, Drag) = 1.0f;

	/** How many times this light ran (a test counter, not model state). */
	int Steps = 0;

	void Swarm(float Dt) override;
	void Swarm(float Dt, int Times) override;
};

/// A PLAIN function the body calls: no owner, no shape, so it is NOT a task -- but it still touches memory, and
/// that has to be declared by someone. `MAHO_DECLARE_FUNCTION_BINDING` binds the declaration to the function
/// itself, so the name and the callee cannot drift (a typo, or an ambiguous overload, fails at the declaration).
/// @param Position The position to advance (written).
/// @param Velocity The velocity to use (read).
/// @param Dt The frame's delta time.
inline void Integrate(float& Position, const float& Velocity, float Dt)
{
	Position += Velocity * Dt;
}
MAHO_DECLARE_FUNCTION_BINDING(FIntegrate, &Integrate,
	MAHO_MEMORY_ACCESS_WRITE(FLight::Position),
	MAHO_MEMORY_ACCESS_READ(FLight::Velocity));

/// The definitions can live next to the declaration or out of line -- both are ordinary C++ (`override` stays on
/// the declaration, never repeated here).
/// @param Dt The frame's delta time.
void FLight::Swarm(float Dt)
{
	Integrate(Position, Velocity, Dt * Drag);
	++Steps;
}

/// @param Dt The frame's delta time.
/// @param Times How many times to advance.
void FLight::Swarm(float Dt, int Times)
{
	for (int Index = 0; Index < Times; ++Index)
	{
		Swarm(Dt);
	}
}

// The task's own accesses are exactly the function's: the function DECLARED them, so the binding INHERITS that
// declaration instead of repeating the fragments -- the same line that keeps them from drifting apart.
//
// The cast pins WHICH overload: `FLight::Swarm` is an overload set (one member per declared shape), and the
// pointer type is what says "the `void(float)` one" -- and, at the same time, that its owner is `FLight`.
MAHO_DECLARE_FUNCTION_BINDING(FLightSwarm, static_cast<void (FLight::*)(float)>(&FLight::Swarm),
	MAHO_ACCESS_INCLUDE(FIntegrate));

// The SECOND shape of the SAME method is a different node KIND (its own declaration, its own key). Its accesses
// are the same as the first one's, so it INHERITS them from that binding instead of repeating them -- a binding
// exposes its `List`, exactly like a declaration does.
MAHO_DECLARE_FUNCTION_BINDING(FLightSwarmTimes, static_cast<void (FLight::*)(float, int)>(&FLight::Swarm),
	MAHO_ACCESS_INCLUDE(FLightSwarm));

// ── (4) the SAME declaration, as a GENERATOR would WRITE IT ───────────────────────────────────────────────
//
// It is the SAME macro as the hand-written one (a declaration is always anchored to a callable -- there is no
// bare list form any more): only the fragments were produced by a tool instead of typed. A generator that reads
// `FLight::Swarm`'s body emits the region types verbatim (`<Owner>::<Name>Region`).
//
// This block is what test B38 compares against the hand-written binding: it must describe the same memory, or
// the generator is wrong.
MAHO_DECLARE_FUNCTION_BINDING(FLightSwarmScanned, static_cast<void (FLight::*)(float)>(&FLight::Swarm),
	MAHO_MEMORY_ACCESS(FLight::PositionRegion, ::Maho::Core::EMemoryAccess::Write),
	MAHO_MEMORY_ACCESS(FLight::VelocityRegion, ::Maho::Core::EMemoryAccess::Read));

}
}
