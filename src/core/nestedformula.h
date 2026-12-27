#pragma once

#include "ocrdocument.h"
#include <QRegion>
#include <algorithm>

namespace yagf::core {
// Derive nesting from the saved shapes so moving or removing an outline
// cannot leave a dangling parent reference.
inline bool containsFormula(const ImageRegion &parent, const ImageRegion &child)
{
    return !parent.notText && parent.content == "mixed" && !child.notText && child.content == "math" &&
        parent.bounds.contains(child.bounds) && parent.bounds != child.bounds &&
        (parent.parts.isEmpty() || (child.shape() - parent.shape()).isEmpty());
}

inline bool nestedFormula(const ImageRegion &child, const QVector<ImageRegion> &regions)
{
    return child.content == "math" && std::ranges::any_of(regions, [&](const auto &parent) {
        return containsFormula(parent, child);
    });
}

inline bool hasNestedFormulas(const ImageRegion &parent, const QVector<ImageRegion> &regions)
{
    return parent.content == "mixed" && std::ranges::any_of(regions, [&](const auto &child) {
        return containsFormula(parent, child);
    });
}
}
