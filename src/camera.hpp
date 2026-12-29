#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace camera {

struct Vector {
    double x, y, z;
    Vector operator+(Vector b) const { return {x + b.x, y + b.y, z + b.z}; }
    Vector operator-(Vector b) const { return {x - b.x, y - b.y, z - b.z}; }
    Vector operator*(double scale) const { return {x * scale, y * scale, z * scale}; }
};

struct Rotator { double pitch, yaw, roll; };
struct Matrix { double m[4][4]; };

struct Quaternion {
    double x, y, z, w;

    Quaternion operator*(Quaternion b) const {
        return {w * b.x + x * b.w + y * b.z - z * b.y,
                w * b.y - x * b.z + y * b.w + z * b.x,
                w * b.z + x * b.y - y * b.x + z * b.w,
                w * b.w - x * b.x - y * b.y - z * b.z};
    }

    Quaternion inverse() const { return {-x, -y, -z, w}; }

    double dot(Quaternion b) const { return x * b.x + y * b.y + z * b.z + w * b.w; }

    Quaternion normalized() const {
        const auto length = std::sqrt(dot(*this));
        return length > 0 ? Quaternion{x / length, y / length, z / length, w / length} : Quaternion{0, 0, 0, 1};
    }

    Vector rotate(Vector value) const {
        const auto rotated = *this * Quaternion{value.x, value.y, value.z, 0} * inverse();
        return {rotated.x, rotated.y, rotated.z};
    }
};

struct Frustum { double left, right, down, up; };
struct Pose { Vector position; Quaternion rotation; };
struct EyeView { Pose pose; Frustum frustum; };

inline EyeView culling_view(const std::array<EyeView, 2>& eyes) {
    const auto midpoint = (eyes[0].pose.position + eyes[1].pose.position) * 0.5;
    const auto left = eyes[0].pose.rotation;
    const auto right = eyes[1].pose.rotation;
    const auto sign = left.dot(right) < 0 ? -1.0 : 1.0;
    const auto rotation = Quaternion{left.x + sign * right.x, left.y + sign * right.y,
                                     left.z + sign * right.z, left.w + sign * right.w}.normalized();
    const auto inverse = rotation.inverse();
    Frustum bounds{-0.1, 0.1, -0.1, 0.1};
    for (const auto& eye : eyes) {
        const auto relative = inverse * eye.pose.rotation;
        for (const double horizontal : {eye.frustum.left, eye.frustum.right}) {
            for (const double vertical : {eye.frustum.down, eye.frustum.up}) {
                const auto ray = relative.rotate({1, horizontal, vertical});
                const auto forward = std::max(ray.x, 0.01);
                bounds.left = std::min(bounds.left, ray.y / forward);
                bounds.right = std::max(bounds.right, ray.y / forward);
                bounds.down = std::min(bounds.down, ray.z / forward);
                bounds.up = std::max(bounds.up, ray.z / forward);
            }
        }
    }

    // Include both eye origins as well as their outer rays in the visibility frustum.
    constexpr double margin = 1.03;
    bounds = {bounds.left * margin, bounds.right * margin, bounds.down * margin, bounds.up * margin};
    double setback = 0;
    for (const auto& eye : eyes) {
        const auto offset = inverse.rotate(eye.pose.position - midpoint);
        const auto horizontal = offset.y >= 0 ? offset.y / bounds.right : offset.y / bounds.left;
        const auto vertical = offset.z >= 0 ? offset.z / bounds.up : offset.z / bounds.down;
        setback = std::max(setback, std::max(horizontal, vertical) - offset.x);
    }
    return {{midpoint - rotation.rotate({setback + 0.12, 0, 0}), rotation}, bounds};
}

inline constexpr double degrees_to_radians = std::numbers::pi / 180.0;

inline Quaternion from_rotator(Rotator value) {
    const auto pitch = -value.pitch * degrees_to_radians / 2;
    const auto yaw = value.yaw * degrees_to_radians / 2;
    const auto roll = -value.roll * degrees_to_radians / 2;
    return Quaternion{0, 0, std::sin(yaw), std::cos(yaw)} *
           Quaternion{0, std::sin(pitch), 0, std::cos(pitch)} *
           Quaternion{std::sin(roll), 0, 0, std::cos(roll)};
}

inline Rotator to_rotator(Quaternion q) {
    const auto pitch = std::clamp(2 * (q.w * q.y - q.z * q.x), -1.0, 1.0);
    if (std::abs(pitch) > 0.999999) {
        // Yaw and roll are coupled at the pole. Keep their combined rotation.
        return {-std::copysign(90.0, pitch), 2 * std::atan2(q.z, q.w) / degrees_to_radians, 0};
    }
    return {-std::asin(pitch) / degrees_to_radians,
            std::atan2(2 * (q.w * q.z + q.x * q.y), 1 - 2 * (q.y * q.y + q.z * q.z)) / degrees_to_radians,
           -std::atan2(2 * (q.w * q.x + q.y * q.z), 1 - 2 * (q.x * q.x + q.y * q.y)) / degrees_to_radians};
}

inline bool set_frustum(Matrix& matrix, double left, double right, double down, double up) {
    const auto width = right - left;
    const auto height = up - down;
    if (!std::isfinite(width) || !std::isfinite(height) || width <= 0 || height <= 0) return false;
    matrix.m[0][0] = 2 / width;
    matrix.m[1][1] = 2 / height;
    matrix.m[2][0] = -(right + left) / width;
    matrix.m[2][1] = -(up + down) / height;
    return true;
}

inline bool set_frustum(Matrix& matrix, Frustum frustum) {
    return set_frustum(matrix, frustum.left, frustum.right, frustum.down, frustum.up);
}

}
