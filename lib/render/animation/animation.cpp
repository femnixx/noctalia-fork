#include "render/animation/animation.h"

#include <algorithm>
#include <cmath>

float applyEasing(Easing easing, float t) {
  t = std::clamp(t, 0.0F, 1.0F);

  switch (easing) {
  case Easing::Linear:
    return t;

  case Easing::EaseInQuad:
    return t * t;

  case Easing::EaseOutQuad:
    return t * (2.0F - t);

  case Easing::EaseInOutQuad:
    if (t < 0.5F) {
      return 2.0F * t * t;
    }
    return -1.0F + (4.0F - 2.0F * t) * t;

  case Easing::EaseOutCubic: {
    const float f = t - 1.0F;
    return f * f * f + 1.0F;
  }

  case Easing::EaseInOutCubic: {
    if (t < 0.5F) {
      return 4.0F * t * t * t;
    }

    const float f = 2.0F * t - 2.0F;
    return 0.5F * f * f * f + 1.0F;
  }

  case Easing::EaseOutBack: {
    constexpr float c1 = 1.70158F;
    constexpr float c3 = c1 + 1.0F;
    const float f = t - 1.0F;
    return 1.0F + c3 * f * f * f + c1 * f * f;
  }

  case Easing::Spring: {
    // Damped spring step response (stiffness k, damping ratio zeta), under-damped.
    // x(t) = 1 - e^(-zeta*omega*t) * (cos(omega_d t) + (zeta / sqrt(1-zeta^2)) * sin(omega_d t))
    // with omega = sqrt(k), omega_d = omega * sqrt(1-zeta^2). Overshoots slightly then
    // settles, so values can briefly exceed [0,1] on either side of the target.
    constexpr float stiffness = 170.0F;
    constexpr float dampingRatio = 0.72F;
    const float omega = std::sqrt(stiffness);
    const float zetaSq = dampingRatio * dampingRatio;
    const float radicand = std::max(0.0F, 1.0F - zetaSq);
    const float omegaD = omega * std::sqrt(radicand);
    const float decay = std::exp(-dampingRatio * omega * t);
    const float oscillation = (omegaD > 0.0F)
        ? std::cos(omegaD * t) + (dampingRatio / std::sqrt(radicand)) * std::sin(omegaD * t)
        : 1.0F;
    return 1.0F - decay * oscillation;
  }
  }

  return t;
}
