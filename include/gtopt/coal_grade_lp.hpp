/**
 * @file      coal_grade_lp.hpp
 * @brief     Registry wrapper for ``CoalGrade`` (no LP rows)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A grade is data read by ``CoalGeneratorLinkLP`` (heating value,
 * sulfur) and ``EmissionSourceLP`` (emission factors per tonne).  Pure
 * registry like ``EmissionLP``: no ``add_to_lp`` / ``add_to_output``.
 */

#pragma once

#include <gtopt/coal_grade.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/object_lp.hpp>

namespace gtopt
{

class CoalGradeLP : public ObjectLP<CoalGrade>
{
public:
  using Base = ObjectLP<CoalGrade>;

  explicit CoalGradeLP(const CoalGrade& grade, const InputContext& ic)
      : Base(grade, ic, Element::class_name)
  {
  }

  [[nodiscard]] constexpr auto&& coal_grade(this auto&& self) noexcept
  {
    return self.object();
  }
};

using CoalGradeLPSId = ObjectSingleId<CoalGradeLP>;

static_assert(CoalGradeLP::Element::class_name == LPClassName {"CoalGrade"},
              "CoalGrade::class_name must remain \"CoalGrade\"");

}  // namespace gtopt
