//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>

#include "edit/operators/models/i_operator_model.hpp"
#include "edit/runtime/adjustment_runtime.hpp"
#include "edit/runtime/parameter_arena.hpp"
#include "edit/runtime/parameter_binding.hpp"

namespace altraw {

/**
 * @brief Bind or refresh one Grade GPU slot from typed Model fields.
 *
 * Packs @ref MakeGradeRuntimeParams (@ref MakeCurveGradeRuntimeParams for Curve, four records)
 * only when the slot is missing or holds values from another Model revision than @p model's.
 * Writes the packed GPU layout into the existing ParameterArena and records the revision there.
 * Reads the Model only; the caller uploads with
 * @ref ParameterArena::UploadDirty.
 *
 * @throws std::runtime_error if a new record contains a nonfinite parameter.
 * @return true when the slot was packed in this call.
 */
template <class Backend>
auto BindOrRefreshGradeRuntimeSlot(ParameterArena<Backend>& arena, const ParameterSlotKey& key,
                                   const IOperatorModel& model, AdjustmentBehavior behavior)
    -> bool {
  const auto revision = model.Revision();
  const bool missing  = !arena.Contains(key);
  if (!missing && arena.AppliedRevision(key) == revision) {
    return false;
  }

  // The argument packs before the slot is bound, so a packing error leaves no slot.
  const auto bind_and_write = [&](const auto& packed) {
    if (missing) {
      constexpr auto bytes = static_cast<std::uint32_t>(sizeof(std::decay_t<decltype(packed)>));
      const ParameterFieldBinding field{DirtyFieldMask{kGradeRuntimeParamDirtyBit}, 0, 0, bytes};
      arena.BindSlot(key, bytes, std::span{&field, 1});
    }
    arena.WritePackedSlot(key, packed, revision);
  };
  // Reject invalid parameters before they reach an adjustment or its Mixer. Only new
  // revisions pay for this check. A failed pack must not mark a slot current.
  const auto validate = [&](const GradeAdjustmentParams& record) {
    for (float value : record.values)
      if (!std::isfinite(value))
        throw std::runtime_error("Nonfinite Grade parameter on " +
                                 std::string{key.node_id.Value()} + " in " +
                                 std::string{model.Type().Text()});
  };
  if (behavior == AdjustmentBehavior::Curve) {
    const auto curve = MakeCurveGradeRuntimeParams(model);
    for (const auto& record : curve) validate(record);
    bind_and_write(curve);
  } else {
    const auto record = MakeGradeRuntimeParams(model, behavior);
    validate(record);
    bind_and_write(record);
  }
  return true;
}

/**
 * @brief @ref GradePointRecordsHaveNoEffect of a packed Grade slot in the arena host mirror.
 *
 * Reads the records after the slot has been bound or refreshed. Does not read the Model.
 */
template <class Backend>
[[nodiscard]] auto PackedGradeSlotHasNoEffect(const ParameterArena<Backend>& arena,
                                              const ParameterSlotKey&        key,
                                              AdjustmentBehavior behavior) -> bool {
  const auto&       binding = arena.Binding(key);
  const std::size_t count   = behavior == AdjustmentBehavior::Curve ? kCurveGradeRecordCount : 1U;
  if (binding.size < count * kGradeRuntimeParamBytes) {
    throw std::runtime_error("ParameterArena: Grade slot is smaller than the GPU layout");
  }
  CurveGradeRuntimeParams records{};
  std::memcpy(records.data(), arena.HostSpan().data() + binding.offset,
              count * sizeof(GradeAdjustmentParams));
  return GradePointRecordsHaveNoEffect(behavior, std::span{records.data(), count});
}

/**
 * @brief Read values[0] from a packed Grade slot in the arena host mirror.
 *
 * Used for the LLF slider check and Metal neighborhood enable checks after the slot
 * has been bound or refreshed. Does not read the Model or allocate a DTO.
 */
template <class Backend>
[[nodiscard]] auto PackedGradeControlValue(const ParameterArena<Backend>& arena,
                                           const ParameterSlotKey&        key) -> float {
  const auto& binding = arena.Binding(key);
  if (binding.size < kGradeRuntimeParamBytes) {
    throw std::runtime_error("ParameterArena: Grade slot is smaller than the GPU layout");
  }
  float value = 0.0f;
  std::memcpy(&value,
              arena.HostSpan().data() + binding.offset + offsetof(GradeAdjustmentParams, values),
              sizeof(value));
  return value;
}

}  // namespace altraw
