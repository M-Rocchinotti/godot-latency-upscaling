// The camera values Streamline's common constants want (cameraNear / Far / FOV / AspectRatio and the
// camera's axes), taken from the projection Godot hands a CompositorEffect.
//
// RenderSceneData.get_cam_projection() is not the camera's own projection but
//     depth correction * projection          (render_scene_data_rd.cpp, Projection::set_depth_correction)
// i.e. clip z remapped to reverse Z in 0..1 (z' = -0.5 z + 0.5 w) and, for a flipped target, y negated.
// With Godot's perspective projection (near n, far f, m[column][row]):
//     m[2][2] = n / (f - n)      m[3][2] = n f / (f - n)      m[2][3] = -1      m[3][3] = 0
// and with its orthographic one:
//     m[2][2] = 1 / (f - n)      m[3][2] = f / (f - n)        m[2][3] = 0       m[3][3] = 1
// so depth is 1 at the near plane and 0 at the far plane. Projection::get_z_near() / get_z_far() /
// get_aspect() / get_fov() assume the uncorrected OpenGL-style matrix and return nonsense for this
// one (a negative near, far equal to near, a negative aspect), hence this helper.
//
// DLSS Super Resolution ignores these values; DLSS Frame Generation uses them.
//
// Pure C++ (header only), unit-tested against matrices built the way Godot builds them.
#pragma once

#include <cmath>

namespace lu::upscale {

// Reported as the far distance when the matrix has no finite far plane (an infinite far, or a far /
// near ratio beyond what 32-bit floats keep in m[2][2]). The far distance is as exact as Godot's
// matrix allows: m[2][2] = n / (f - n) is the difference of two floats near 1, so its relative error
// is about 1.2e-7 * f / n (up to 1 % for Godot's default camera, near 0.05 and far 4000). The near
// distance is exact to float precision.
inline constexpr float CAMERA_FAR_UNBOUNDED = 1.0e9f;

struct CameraConstants {
	float z_near = 0.0f; // distance of the near plane, positive
	float z_far = 0.0f; // distance of the far plane, positive (CAMERA_FAR_UNBOUNDED: none)
	float fov_y = 0.0f; // vertical field of view in radians (0 for an orthographic projection)
	float aspect = 0.0f; // width / height
	bool orthographic = false;
};

// `m` is Godot's column-major layout, m[column][row], of the depth-corrected view-to-clip matrix
// (with or without jitter: the jitter only touches the x and y rows' w terms, which are not used
// for a symmetric frustum; for an asymmetric one pass the matrix without jitter).
inline CameraConstants camera_constants(const float m[4][4]) {
	CameraConstants out;
	const float sx = std::fabs(m[0][0]);
	const float sy = std::fabs(m[1][1]); // the sign is the Y flip of the correction
	out.aspect = sx > 0.0f ? sy / sx : 0.0f;
	out.orthographic = m[2][3] == 0.0f;
	const float a = m[2][2];
	const float b = m[3][2];
	if (out.orthographic) {
		// depth = (a z + b) / m[3][3] with z = -distance: 1 at the near plane, 0 at the far plane.
		const float w = m[3][3] != 0.0f ? m[3][3] : 1.0f;
		const bool finite = a > 0.0f;
		out.z_near = finite ? (b - w) / a : 0.0f;
		out.z_far = finite ? b / a : CAMERA_FAR_UNBOUNDED;
		out.fov_y = 0.0f;
		return out;
	}
	// Perspective: clip w = -m[2][3]-scaled distance (m[2][3] is -1 in Godot's matrices).
	const float w_scale = -m[2][3];
	const float an = a / w_scale;
	const float bn = b / w_scale;
	// depth = (-an d + bn) / d: 1 at d = bn / (1 + an), 0 at d = bn / an.
	out.z_near = 1.0f + an != 0.0f ? bn / (1.0f + an) : 0.0f;
	const float z_far = an > 0.0f ? bn / an : CAMERA_FAR_UNBOUNDED;
	out.z_far = std::isfinite(z_far) && z_far < CAMERA_FAR_UNBOUNDED ? z_far : CAMERA_FAR_UNBOUNDED;
	if (sy > 0.0f) {
		// The frustum's top and bottom angles; equal for a symmetric frustum (m[2][1] == 0), where this
		// is 2 atan(1 / m[1][1]).
		const float offset = m[2][1] / w_scale;
		out.fov_y = std::atan2(1.0f + offset, sy) + std::atan2(1.0f - offset, sy);
	}
	return out;
}

// A camera axis as a unit vector (a scaled camera node scales its basis). A zero-length axis is
// copied unchanged.
inline void normalized_axis(const float axis[3], float out[3]) {
	const float length = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
	const float scale = length > 0.0f ? 1.0f / length : 1.0f;
	for (int i = 0; i < 3; ++i) {
		out[i] = axis[i] * scale;
	}
}

} // namespace lu::upscale
