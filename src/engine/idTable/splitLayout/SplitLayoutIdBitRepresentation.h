// Copyright 2026 The QLever Authors, in particular:
//
// 2026 Pascal Keßler <kesslerp@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// You may not use this file except in compliance with the Apache 2.0 License,
// which can be found in the `LICENSE` file at the root of the QLever project.

#ifndef QLEVER_SRC_ENGINE_IDTABLE_SPLITLAYOUT_SPLITLAYOUTIDBITREPRESENTATION_H
#define QLEVER_SRC_ENGINE_IDTABLE_SPLITLAYOUT_SPLITLAYOUTIDBITREPRESENTATION_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <ostream>
#include <string>
#include <type_traits>
#include <utility>

#include "backports/three_way_comparison.h"

namespace columnBasedIdTable::splitLayout {

// The raw bit representation of an `Id` in the experimental split layout: a
// full 64-bit payload word and a datatype byte, kept apart (unlike the legacy
// `ValueId`, which packs both into a single 64-bit word). The comparison is
// datatype-major (first by `datatype_`, then by `payload_`), which is
// consistent with the ordering of the legacy `ValueId`s (as long as no
// `LocalVocabIndex` is involved).
struct SplitLayoutIdBitRepresentation {
  using PayloadType = uint64_t;
  using DatatypeType = uint8_t;

  PayloadType payload_;

  // The datatype byte in the lowest byte of a full word, the constructor below
  // sets the other 7 bytes to zero. On little endian, the 16 bytes in memory
  // are the same as with a datatype byte followed by 7 zero bytes of padding.
  //
  // NOTE: A word instead of a byte and an array of padding bytes, so that the
  // compiler can keep a bit representation in two registers instead of writing
  // it to the stack with one store per member.
  PayloadType datatype_;

  // Default construction of an uninitialized bit representation, like for an
  // `Id`.
  SplitLayoutIdBitRepresentation() = default;

  constexpr SplitLayoutIdBitRepresentation(DatatypeType datatype,
                                           PayloadType payload)
      : payload_{payload}, datatype_{datatype} {}

  QL_DEFINE_CUSTOM_THREEWAY_OPERATOR_LOCAL_CONSTEXPR(
      SplitLayoutIdBitRepresentation)

  // Compare the datatype byte first and then the payload bits as unsigned
  // integers, analogously to the bitwise comparison of the upcoming
  // `SplitLayoutId`.
  //
  // NOTE: The defaulted comparison would compare the members in the order of
  // their declaration, so first the `payload_`.
  [[nodiscard]] constexpr ql::strong_ordering compareThreeWay(
      const SplitLayoutIdBitRepresentation& other) const {
    return compareThreeWay(datatype(), payload_, other.datatype(),
                           other.payload_);
  }

  // The same on the datatype and the payload directly. Also used by `IdRef`,
  // which reads them from two arrays.
  [[nodiscard]] static constexpr ql::strong_ordering compareThreeWay(
      DatatypeType typeA, PayloadType payloadA, DatatypeType typeB,
      PayloadType payloadB) {
    return typeA != typeB ? ql::compareThreeWay(typeA, typeB)
                          : ql::compareThreeWay(payloadA, payloadB);
  }

  // The datatype byte.
  //
  // NOTE: Always read the datatype with this function. An `IdRef` only writes
  // the lowest byte of `datatype_`, so the other bytes are not zero if the `Id`
  // was not initialized before.
  [[nodiscard]] constexpr DatatypeType datatype() const {
    return static_cast<DatatypeType>(datatype_);
  }

  // Equal iff the datatype and the payload are equal, like `compareThreeWay`
  // above.
  //
  // NOTE: Not defaulted, because only the lowest byte of `datatype_` may be
  // compared (see `datatype()`).
  constexpr bool operator==(const SplitLayoutIdBitRepresentation& other) const {
    return isEqual(datatype(), payload_, other.datatype(), other.payload_);
  }

  // The same on the datatype and the payload directly, like the static
  // `compareThreeWay` above.
  //
  // NOTE: `&` instead of `&&`, so that there is no branch. GCC compiles it to
  // `cmp` and `ccmp`, XOR and OR of the two fields need more instructions.
  [[nodiscard]] static constexpr bool isEqual(DatatypeType typeA,
                                              PayloadType payloadA,
                                              DatatypeType typeB,
                                              PayloadType payloadB) {
    return (typeA == typeB) & (payloadA == payloadB);
  }

  // `compareThreeWay(...) < 0` on the datatype and the payload directly.
  //
  // NOTE: `|` and `&` instead of `||` and `&&`, so that the compiler does not
  // branch on the equality of the datatypes.
  [[nodiscard]] static constexpr bool isLess(DatatypeType typeA,
                                             PayloadType payloadA,
                                             DatatypeType typeB,
                                             PayloadType payloadB) {
    return (typeA < typeB) | ((typeA == typeB) & (payloadA < payloadB));
  }
#ifdef QLEVER_CPP_17
  constexpr bool operator!=(const SplitLayoutIdBitRepresentation& other) const {
    return !(*this == other);
  }
#endif

  // Return the bit representation of the smallest `Id` that is greater
  // than the `Id` of this bit representation. The overflow of the
  // payload carries into the datatype byte, analogously to the increment of
  // the single integer in the packed 64-bit representation of the legacy
  // `ValueId`.
  [[nodiscard]] constexpr SplitLayoutIdBitRepresentation incremented() const {
    if (payload_ == std::numeric_limits<PayloadType>::max()) {
      return {static_cast<DatatypeType>(datatype() + 1), 0};
    }
    return {datatype(), payload_ + 1};
  }

  // Enable hashing in abseil (required by `ad_utility::HashSet` and
  // `ad_utility::HashMap`).
  //
  // NOTE: Not with `QL_DEFINE_DEFAULTED_HASH`, because only the lowest byte of
  // `datatype_` may be hashed (see `datatype()`).
  template <typename H>
  friend H AbslHashValue(H hashState,
                         const SplitLayoutIdBitRepresentation& rep) {
    return H::combine(std::move(hashState), rep.payload_, rep.datatype());
  }

  // The bit representation can be serialized by simply copying its bytes
  // (including the 7 zero bytes of `datatype_`).
  template <typename U>
  friend std::true_type allowTrivialSerialization(
      SplitLayoutIdBitRepresentation, U);

  // Support for `absl::StrCat` etc., analogous to the stringification of the
  // legacy single-integer bit representation.
  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SplitLayoutIdBitRepresentation& rep) {
    sink.Append(std::to_string(rep.datatype()));
    sink.Append(":");
    sink.Append(std::to_string(rep.payload_));
  }

  // This operator is only used for debugging and testing.
  friend std::ostream& operator<<(std::ostream& ostr,
                                  const SplitLayoutIdBitRepresentation& rep) {
    return ostr << static_cast<int>(rep.datatype()) << ':' << rep.payload_;
  }
};

// The `payload_` is followed by the `datatype_` word, and there are no bytes
// that the compiler adds implicitly (and leaves uninitialized).
static_assert(offsetof(SplitLayoutIdBitRepresentation, payload_) == 0);
static_assert(offsetof(SplitLayoutIdBitRepresentation, datatype_) ==
              sizeof(SplitLayoutIdBitRepresentation::PayloadType));
static_assert(sizeof(SplitLayoutIdBitRepresentation) == 16);
static_assert(
    std::has_unique_object_representations_v<SplitLayoutIdBitRepresentation>);
}  // namespace columnBasedIdTable::splitLayout

// Make `SplitLayoutIdBitRepresentation` usable as a key of `std` hash
// containers.
template <>
struct std::hash<
    columnBasedIdTable::splitLayout::SplitLayoutIdBitRepresentation> {
  size_t operator()(
      const columnBasedIdTable::splitLayout::SplitLayoutIdBitRepresentation&
          rep) const noexcept {
    using PayloadType = columnBasedIdTable::splitLayout::
        SplitLayoutIdBitRepresentation::PayloadType;
    return std::hash<PayloadType>{}(
        rep.payload_ ^ (static_cast<PayloadType>(rep.datatype()) << 56));
  }
};

#endif  // QLEVER_SRC_ENGINE_IDTABLE_SPLITLAYOUT_SPLITLAYOUTIDBITREPRESENTATION_H
