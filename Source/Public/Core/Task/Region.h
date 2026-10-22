/// @file
/// @brief The REGION LANGUAGE: what a piece of memory is declared as, and the vocabulary a declaration is worth
///        -- its NAME, its identity TOKEN, and whether it has one copy per instance.
///
/// This is the MEMORY side of the declaration layer, and it stops at the declaration: `MAHO_FIELD` gives a piece
/// of memory a name (plus its storage), `MAHO_DECLARE_REGION` names memory some object owns. What the name is
/// FOR is being referenced by an access list (`MAHO_MEMORY_ACCESS_*`), which is the function side's business.
///
/// Nothing here observes anything. An earlier iteration carried a property wrapper and a Debug "honesty check"
/// (declared vs actually touched); both were removed (see design D29) because the declaration has to be settled
/// before a verifier can be designed -- and a verifier is a diagnostic, never a source of edges.
///
/// ## What is a protocol here and what is syntax
///
///   * **protocol / vocabulary** (no macro): `CRegion`, `TRegionName`, `RegionName`, `RegionToken`,
///     `FRegionTag`, `UsesSpelledName`, `IsPerInstanceRegion`, `TAccess`;
///   * **syntax** (what a layer WRITES): `MAHO_DECLARE_REGION`, `MAHO_FIELD`, `MAHO_MEMORY_ACCESS`,
///     `MAHO_ACCESS_INCLUDE`/`NONE`/`MEMBERS`;
///   * **identity / rows**: `RegisterDeclaredAccesses`, `DeclarationToken`, `ForEachDeclaredAccess` -- what a
///     dump and a token read, never what the derivation goes through.
///
/// A region is a TYPE, and its identity IS that type: nothing here can be misspelled into a wrong region, and a
/// declaration never names a string. The one naming rule: a region type is `<Name>Region` and callers name the
/// MEMORY (`Name`) -- `MAHO_MEMORY_ACCESS_*` appends the suffix, so it never appears at a call site.
#pragma once


#include <Core/Fatal.h>
#include <Core/MetaData.h>
#include <Core/Task/Access.h>
#include <Core/Task/Declaration.h>
#include <Core/TypeList.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho
{
namespace Core
{

// ── 1. regions ─────────────────────────────────────────────────────────────────────────────────────────

/// @brief A region's readable NAME -- the only thing a declaration has to state about a region besides the
///        type itself (which IS the identity, so nothing here can be misspelled into a wrong region).
/// @tparam TRegion The region type.
template <typename TRegion>
struct TRegionName
{
	/// @brief The empty default: a type that has not been declared a region (see `MAHO_DECLARE_REGION`).
	static constexpr std::string_view value{};
};

/// @brief Declares a type as a REGION (a piece of memory work items may be ordered against). At namespace
///        scope, once per region; write the type's qualified name, so the dump is unambiguous.
///
/// INTERNAL, and the exception rather than the rule: a piece of memory that some object OWNS is a
/// `MAHO_FIELD` (which names its region itself, so nothing is named by hand). This is only for memory no
/// object owns -- a scratch buffer, an arena, a resource handle -- where the region is a bare ordering identity
/// with no storage and no handle. Application code does not call it.
/// @param TRegion The region type (a tag type is enough; a nested type splits a bigger thing).
#define MAHO_DECLARE_REGION(TRegion)                                                                     \
	template <>                                                                                          \
	struct ::Maho::Core::TRegionName<TRegion>                                                            \
	{                                                                                                    \
		inline static constexpr std::string_view value = #TRegion;                                       \
	}

/// @brief The marker a region type inherits when it has no hand-written name: a field's nested tag, e.g.
///
/// `MAHO_DECLARE_REGION` must be written at namespace scope, which a nested tag cannot have -- so a region that
/// lives inside a type says so by INHERITING this, and its name/token come from the compiler's spelling of the
/// type. Opt-in by inheritance keeps the "declared before it can be used" check intact: a type that neither
/// declares a name nor inherits this marker is still not a region.
struct FRegionTag
{
};

/// @brief Whether a type identifies its region by the compiler's spelling (a marked tag) rather than by a
///        `MAHO_DECLARE_REGION` name.
/// @tparam TRegion The region type.
template <typename TRegion>
inline constexpr bool UsesSpelledName = std::is_base_of_v<FRegionTag, TRegion>;

/// @brief Whether a region is PER-INSTANCE: two copies of it are two pieces of memory, so the ledger keys them
///        apart. It is what a property tag (`FRegionTag`) is.
///
/// A declared tag region is the opposite: a SINGLETON -- the region itself is the one piece of memory -- so it
/// keeps a single key (null instance).
///
/// This is what replaced the old "hand-off channel" marker: a double-buffered ring is two INSTANCES (two
/// buffers, or the K slots of a slice array), so the ledger derives no edge between them and nothing has to be
/// exempted by hand. The escape hatch that remains is `Exempt`: per pair, and a broken writer chain is reported.
/// @tparam TRegion The region type.
template <typename TRegion>
inline constexpr bool IsPerInstanceRegion = std::is_base_of_v<FRegionTag, TRegion>;

/// @brief A region's readable NAME (what a dump prints), for every kind of region.
///
/// A DECLARED region answers with the name its `MAHO_DECLARE_REGION` spelled; a marked tag (a property's)
/// answers with the compiler's spelling of its type, which is why it needs no hand-written name at all.
/// @tparam TRegion The region type.
/// @return The name (empty when the type is not a region).
template <typename TRegion>
[[nodiscard]] constexpr std::string_view RegionName() noexcept
{
	if constexpr (UsesSpelledName<TRegion>)
	{
		return ::Maho::TypeSpelling<TRegion>();
	}
	else
	{
		return TRegionName<TRegion>::value;
	}
}

/// @brief Whether a type is a region: declared with `MAHO_DECLARE_REGION` (a singleton), or a marked tag (what
///        a property is: per-instance).
template <typename TRegion>
concept CRegion = requires
{
	{ RegionName<TRegion>() } -> std::convertible_to<std::string_view>;
} && (RegionName<TRegion>().size() > 0);

/// @brief The token a region is identified by.
///
/// A DECLARED region uses the address of its name (stable for the process, and the same everywhere it is
/// expanded). A marked tag has no such name to point at, so it uses its own store row (`TypeToken`), keyed by
/// the compiler's spelling -- which every module writes identically, so the row (and therefore the token) is
/// one value per process, exactly like a declared region's.
/// @tparam TRegion The region type.
/// @return The token (never dereferenced, only compared).
template <CRegion TRegion>
[[nodiscard]] const void* RegionToken() noexcept
{
	if constexpr (UsesSpelledName<TRegion>)
	{
		return ::Maho::TypeToken<TRegion>();      // a store row keyed by the spelling: one value per process
	}
	else
	{
		return static_cast<const void*>(&TRegionName<TRegion>::value);
	}
}

/// @brief Declares a FIELD: its NAME (the region tag a declaration refers to), its storage, and no channel.
///
/// This is the ATOMIC memory declaration -- every field form is this one plus a different storage shape, and what
/// "giving a piece of memory a name" means here is exactly the two lines it emits:
///
///     struct FEntity
///     {
///         MAHO_FIELD(float, Drag);           // -> struct DragRegion : FRegionTag { FValue = float; };
///                                            //    float Drag;
///         MAHO_FIELD(float, Speed) = 3.0f;   // the storage is a member, so it can be initialized as one
///     };
///
///     MAHO_DECLARE_FUNCTION_BINDING(FPhysicsTick, &PhysicsTick,
///         MAHO_MEMORY_ACCESS_WRITE(FEntity::Drag));          // the field is DECLARABLE by name
///
/// What it does NOT give: any handle. A named field is DECLARABLE (an access list can order it against other
/// work); there is no handle and no observation channel, and that is deliberate -- see design D29
/// for why the declaration layer stops at declaring.
/// declaration it cannot verify, not a claim it accepts.
///
/// The tag derives from `FRegionTag`, so the region is PER-INSTANCE: its copies are "this field of every object",
/// and `(region, instance)` names exactly one of them.
/// @param Type The value type (it becomes the region's `FValue`).
/// @param Name The member's name (its region tag is `Name##Region`).
#define MAHO_FIELD(Type, Name)                                                                            \
	struct Name##Region : ::Maho::Core::FRegionTag                                                       \
	{                                                                                                    \
		/** @brief The value type this memory stores: what a binding of it may bind. */                   \
		using FValue = Type;                                                                              \
	};                                                                                                   \
	Type Name

// ── 2. access, as a TYPE ───────────────────────────────────────────────────────────────────────────────

/// @brief What a region stores (`TRegion::FValue`), or `void` when it declares nothing -- a bare
///        `MAHO_DECLARE_REGION` tag is only an ordering identity, so it has no value type at all.
/// @tparam TRegion The region type.
template <typename TRegion>
struct TValueOf
{
	/// @brief No declared value type.
	using FType = void;
};

/// @brief The one case that has one.
/// @tparam TRegion The region type.
template <typename TRegion>
	requires requires { typename TRegion::FValue; }
struct TValueOf<TRegion>
{
	/// @brief What the region declares it stores.
	using FType = typename TRegion::FValue;
};

/// @brief Which type the ELEMENTS of a region have (`T[4]`, `std::array<T,N>`, `std::vector<T>`), or `void` when
///        the region is not a container.
///
/// It is read off the region's `FValue`, which `MAHO_FIELD` already declared: the element type never has to be
/// written twice. `void` is the honest answer for a plain value, and it is what makes `Element` granularity a
/// compile error on a region that has no elements.
/// @tparam TValue What the region stores.
template <typename TValue>
struct TElementOf
{
	/// @brief No element type (not a container).
	using FType = void;
};

/// @brief A C array: `T[N]` -> `T`.
/// @tparam T The element type.
/// @tparam N The count.
template <typename T, std::size_t N>
struct TElementOf<T[N]>
{
	/// @brief The element type.
	using FType = T;
};

/// @brief A `std::array<T, N>` -> `T`.
/// @tparam T The element type.
/// @tparam N The count.
template <typename T, std::size_t N>
struct TElementOf<std::array<T, N>>
{
	/// @brief The element type.
	using FType = T;
};

/// @brief A `std::vector<T>` -> `T`.
/// @tparam T The element type.
template <typename T>
struct TElementOf<std::vector<T>>
{
	/// @brief The element type.
	using FType = T;
};

/// @brief One access, as a type: this region, this mode, and what the INSTANCE half means for it.
///
/// A type, so it can live in a type list and be checked by the compiler. The granularity never changes the
/// MODE: it only says whether the copy is the object (`Object`) or an element the call passed (`Element`).
/// @tparam TRegion The region (must be declared).
/// @tparam TMode Read or write.
/// @tparam TGranularity Which copy this access is about (see `EMemoryGranularity`).
template <typename TRegion, EMemoryAccess TMode, EMemoryGranularity TGranularity = EMemoryGranularity::Object>
	requires CRegion<TRegion>
struct TAccess
{
	/// @brief The region type.
	using FRegion = TRegion;

	/// @brief The mode.
	static constexpr EMemoryAccess Mode = TMode;

	/// @brief What the instance half means (the object, or an element of it).
	static constexpr EMemoryGranularity Granularity = TGranularity;

	/// @brief The element type when `Granularity == Element` (`void` otherwise, and for a non-container).
	using FElement = typename TElementOf<typename TValueOf<TRegion>::FType>::FType;

	static_assert(Granularity == EMemoryGranularity::Object || !std::is_void_v<FElement>,
		"MAHO_MEMORY_ACCESS: 'Element' granularity needs a region that stores a container (FValue = T[N] / "
		"std::array<T,N> / std::vector<T>) -- there is no element to tell apart otherwise");
};

// ── 3. the declaration ─────────────────────────────────────────────────────────────────────────────────

/// @brief Whether a type carries an access list -- what the ledger and a dump read. A BINDING carries one
///        no fallback, so a type that never declared its accesses is a compile error at the point of use
///        rather than a silently empty list.
///
/// A declaration is a type rather than a tag handed to a traits specialization, because a declaration must
/// also be expressible INSIDE another type: a task declares one per overload, in its own body (see
/// `Core/Task/Task.h`), and an explicit specialization cannot be written there.

/// @brief ONE access, as a fragment: this MEMORY, this mode, and which COPY of it.
///
///     MAHO_MEMORY_ACCESS(FLight::Position, Write, Object)     // 每对象一份：写 Position
///     MAHO_MEMORY_ACCESS(FUploader::Slices, Write, Element)   // 对象内多份：写调用点交进来的那个元素
///
/// The name is the MEMORY (`Owner::Member` or a namespace-scope name); the macro appends `Region`, because a
/// region is always `<Name>Region`. A generated declaration can skip this macro and spell
/// `TTypeList<TAccess<Region, Mode, Granularity>>` directly -- it produces types, not names.
/// @param Name The memory (its region type is `Name` + `Region`).
/// @param Mode `Read` or `Write`.
/// @param Granularity `Object` (the instance is the object the node runs on) or `Element` (the instance is the
///        element the call passed, whose type comes from the region's `FValue`).
#define MAHO_MEMORY_ACCESS(Name, Mode, Granularity)                                                      \
	::Maho::TTypeList<::Maho::Core::TAccess<Name##Region, ::Maho::Core::EMemoryAccess::Mode,             \
		::Maho::Core::EMemoryGranularity::Granularity>>

/// @brief Pulls ANOTHER declaration's accesses into this one: a type-list splice, so it is transitive, free,
///        and a label that was never declared does not compile.
///
/// The meaning is "**X's accesses happen before I return**". That is the whole contract, and it is why a
/// DEFERRED call must not be included: registering a callback (a lambda queued for later, a `std::function`
/// stored in a member, a signal subscription) does not run it during this call, so including its accesses would
/// claim an ordering that never happens. The deferred work belongs to whoever INVOKES it -- ideally as a node of
/// its own (see design D31).
///
/// It composes the list every declaration macro uses -- the binding macros apply it inside their accesses type,
/// exposes its `List`, so `MAHO_ACCESS_INCLUDE(FLightSwarm)` reads as "this node touches everything that node
/// touches -- during this call" -- the ordinary case for an implementation that runs another one synchronously.
/// @param TDecl The declaration (or binding) to include.
#define MAHO_ACCESS_INCLUDE(TDecl) typename TDecl::List

/// @brief The metadata axis a declaration's rows are filed under.
inline constexpr std::string_view KTaskAccess = "TaskAccess";

/// @brief One filed row's SHAPE, as `Core/MetaData.h` keeps it: a region name and a mode (names, not tokens --
///        the store is for humans, see the file comment).
struct FDeclaredAccess
{
	/// @brief The region's name.
	std::string_view Name{};

	/// @brief The mode.
	EMemoryAccess Mode = EMemoryAccess::Read;
};

/// @brief The members a declaration consists of, WITHOUT the type that carries them -- so the same access
///        declaration can be written inside any type (a task's shape, see `Core/Task/Task.h`) as well as at
///        namespace scope (the binding macros apply it there).
/// @param TDecl The declared name (`#TDecl` is what its metadata rows are keyed by, so it must be unique).
/// @param ... The fragments: `MAHO_MEMORY_ACCESS` / `MAHO_ACCESS_INCLUDE`; empty means "touches nothing".
#define MAHO_ACCESS_MEMBERS(TDecl, ...) MAHO_ACCESS_MEMBERS_NAMED(#TDecl, __VA_ARGS__)

/// @brief The same members, with the row key given as an EXPRESSION rather than a token to stringize.
///
/// That is what lets a declaration be keyed by something a token cannot spell: a signature type (see
/// `MAHO_DECLARE_TASK_METHOD_OVERRIDE`, whose key is the signature) or a name the compiler derived. The key
/// is a `std::string` here rather than a literal, because composing one out of two literals is a run-time
/// build; every reader takes it as a `std::string_view` either way.
/// @param Name The row key (any `std::string_view`-convertible expression, evaluated once).
/// @param ... The fragments: `MAHO_ACCESS_*` / `MAHO_ACCESS_INCLUDE` / `MAHO_ACCESS_NONE`.
#define MAHO_ACCESS_MEMBERS_NAMED(Name, ...)                                                            \
	/** @brief The declaration's readable name (what its metadata rows are keyed by). */                  \
	inline static const std::string TagName = Name;                                                      \
                                                                                                        \
	/** @brief The accesses, composed by the compiler. */                                               \
	using List = typename ::Maho::TCatch<__VA_ARGS__>::Type;                                            \
                                                                                                        \
	/** @brief Files the diagnostic rows, once, when this type is instantiated. */                        \
	inline static const bool bFiled = ::Maho::Core::RegisterDeclaredAccesses(TagName, List{})

/// @brief Files one declaration's rows into the metadata store (called by the declaration macros).
///
/// Two things per declaration, and the FIRST is not a diagnostic: its own row (no access suffix), whose
/// ADDRESS is the declaration's identity token -- process-unique, because the store is one object per process
/// (see `Core/MetaData.h`), which is what a key may be built from. An inline static member's address would
/// NOT do: every DLL carries its own copy, so one declaration would hand out two tokens.
/// @tparam TAccesses The declared access types.
/// @param Tag The work item's tag, as a readable string.
/// @return True (so it can initialize a `const bool` member).
template <typename... TAccesses>
bool RegisterDeclaredAccesses(std::string_view Tag, TTypeList<TAccesses...>)
{
	GetMetaData().Register(KTaskAccess, Tag, "");
	((GetMetaData().Register(KTaskAccess, std::string(Tag) + "|"
			+ std::string(RegionName<typename TAccesses::FRegion>()),
			TAccesses::Mode == EMemoryAccess::Write ? "w" : "r")), ...);
	return true;
}

/// @brief A declaration's IDENTITY TOKEN: the address of its own row in the store.
///
/// A token, not a name, and not a hash of one: it is ONE value per declaration for the whole process (the
/// store is one object per process), so a key can fold it directly -- which is why a key never has to hash a
/// string, and why the token is the same in every module (an inline static member's address is not: each DLL
/// carries its own copy of it).
///
/// Comparing tokens is enough for identity; nothing ever dereferences one.
/// @tparam TDecl The declaration (a task's shape, or a plain function's own).
/// @return The token (nullptr only if the declaration never registered, which its macro makes impossible).
template <typename TDecl>
	requires CHasDeclaredAccesses<TDecl>
[[nodiscard]] const void* DeclarationToken() noexcept
{
	static const void* const Cached = GetMetaData().Find(KTaskAccess, TDecl::TagName);
	return Cached;
}

/// @brief Visits every access one declaration made, in no particular order -- the DIAGNOSTIC view (the
///        store's rows), which is what a dump, an audit or a validity check reads.
/// @tparam TDecl The declaration (must have one).
/// @tparam TVisitor Called as `Visit(std::string_view RegionName, EMemoryAccess Mode)`.
/// @param Visit The visitor.
template <typename TDecl, typename TVisitor>
	requires CHasDeclaredAccesses<TDecl>
void ForEachDeclaredAccess(TVisitor&& Visit)
{
	const std::string Prefix = std::string(TDecl::TagName) + "|";
	for (const FMetaDataEntry& Row : GetMetaData().Snapshot(KTaskAccess))
	{
		if (Row.Key.size() <= Prefix.size() || Row.Key.compare(0, Prefix.size(), Prefix) != 0)
		{
			continue;
		}
		Visit(std::string_view(Row.Key).substr(Prefix.size()),
			Row.Value == "w" ? EMemoryAccess::Write : EMemoryAccess::Read);
	}
}

}
}

