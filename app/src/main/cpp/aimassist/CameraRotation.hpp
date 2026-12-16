#pragma once

#include <algorithm>
#include <cmath>

namespace aimbot::camera {

// Angles in degrees, rates in degrees/second. Yaw wraps; pitch does not.
inline float wrap(float angle) {
  return std::remainder(angle, 360.0f);
}

inline float advance(float current, float target, float &velocity,
                     float speed, float dt, bool yaw) {
  if (!std::isfinite(current) || !std::isfinite(target) ||
      !std::isfinite(speed) || !std::isfinite(dt) || dt <= 0.0f) {
    velocity = 0.0f;
    return current;
  }
  dt = std::min(dt, 0.05f);
  speed = std::clamp(speed, 1.0f, 1440.0f);
  const float error = yaw ? wrap(target - current) : target - current;
  const float acceleration = speed * 6.0f;
  // Slow down before reaching the target; proportional control removes drift.
  const float desired = std::copysign(
      std::min({speed, std::sqrt(2.0f * acceleration * std::fabs(error)),
                std::fabs(error) * 14.0f}), error);
  if (!std::isfinite(velocity)) velocity = 0.0f;
  velocity += std::clamp(desired - velocity, -acceleration * dt,
                         acceleration * dt);
  velocity = std::clamp(velocity, -speed, speed);
  float step = velocity * dt;
  if (step * error < 0.0f) step = 0.0f;
  if (std::fabs(step) >= std::fabs(error)) {
    step = error;
    velocity = 0.0f;
  }
  return yaw ? wrap(current + step)
             : std::clamp(current + step, -89.9f, 89.9f);
}

} // namespace aimbot::camera
