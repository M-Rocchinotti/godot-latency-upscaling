// camera_constants(): near, far, field of view and aspect from the projection Godot hands a
// CompositorEffect (RenderSceneData.get_cam_projection(): depth correction * projection). The
// matrices here are built exactly as Godot builds them (Projection::set_perspective /
// set_orthogonal / set_frustum and Projection::set_depth_correction, core/math/projection.cpp),
// in 32-bit floats like the engine.
#include "upscale/camera_constants.h"
#include "test_framework.h"

#include <cmath>
#include <cstring>

using namespace lu::upscale;

namespace {

struct Matrix {
	float m[4][4] = {}; // m[column][row]
};

Matrix identity() {
	Matrix r;
	for (int i = 0; i < 4; ++i) {
		r.m[i][i] = 1.0f;
	}
	return r;
}

// Projection::set_perspective(fovy_degrees, aspect, z_near, z_far, false).
Matrix godot_perspective(float fovy_degrees, float aspect, float z_near, float z_far) {
	const float radians = fovy_degrees / 2.0f * 3.14159265358979323846f / 180.0f;
	const float delta_z = z_far - z_near;
	const float cotangent = std::cos(radians) / std::sin(radians);
	Matrix r = identity();
	r.m[0][0] = cotangent / aspect;
	r.m[1][1] = cotangent;
	r.m[2][2] = -(z_far + z_near) / delta_z;
	r.m[2][3] = -1.0f;
	r.m[3][2] = -2.0f * z_near * z_far / delta_z;
	r.m[3][3] = 0.0f;
	return r;
}

// Projection::set_orthogonal(left, right, bottom, top, z_near, z_far).
Matrix godot_orthogonal(float left, float right, float bottom, float top, float z_near, float z_far) {
	Matrix r = identity();
	r.m[0][0] = 2.0f / (right - left);
	r.m[3][0] = -((right + left) / (right - left));
	r.m[1][1] = 2.0f / (top - bottom);
	r.m[3][1] = -((top + bottom) / (top - bottom));
	r.m[2][2] = -2.0f / (z_far - z_near);
	r.m[3][2] = -((z_far + z_near) / (z_far - z_near));
	r.m[3][3] = 1.0f;
	return r;
}

// Projection::set_frustum(left, right, bottom, top, z_near, z_far).
Matrix godot_frustum(float left, float right, float bottom, float top, float z_near, float z_far) {
	Matrix r;
	r.m[0][0] = 2.0f * z_near / (right - left);
	r.m[1][1] = 2.0f * z_near / (top - bottom);
	r.m[2][0] = (right + left) / (right - left);
	r.m[2][1] = (top + bottom) / (top - bottom);
	r.m[2][2] = -(z_far + z_near) / (z_far - z_near);
	r.m[2][3] = -1.0f;
	r.m[3][2] = -2.0f * z_far * z_near / (z_far - z_near);
	return r;
}

// Projection::set_depth_correction(flip_y) with Godot's defaults (reverse Z, remap to 0..1), then
// add_jitter_offset(jitter): what RenderSceneDataRD::get_cam_projection() multiplies in front.
Matrix godot_depth_correction(bool flip_y, float jitter_x = 0.0f, float jitter_y = 0.0f) {
	Matrix r = identity();
	r.m[1][1] = flip_y ? -1.0f : 1.0f;
	r.m[2][2] = -0.5f;
	r.m[3][2] = 0.5f;
	r.m[3][0] += jitter_x;
	r.m[3][1] += jitter_y;
	return r;
}

Matrix multiply(const Matrix &a, const Matrix &b) { // a * b, column-major (Projection::operator*)
	Matrix r;
	for (int c = 0; c < 4; ++c) {
		for (int row = 0; row < 4; ++row) {
			float sum = 0.0f;
			for (int k = 0; k < 4; ++k) {
				sum += a.m[k][row] * b.m[c][k];
			}
			r.m[c][row] = sum;
		}
	}
	return r;
}

Matrix corrected(const Matrix &projection, bool flip_y, float jitter_x = 0.0f, float jitter_y = 0.0f) {
	return multiply(godot_depth_correction(flip_y, jitter_x, jitter_y), projection);
}

const float PI = 3.14159265358979323846f;

} // namespace

TEST(camera_constants_godots_own_getters_would_be_wrong_for_this_matrix) {
	// Godot's default camera (near 0.05, far 4000, fov 75) at 16:9, as the render thread sees it.
	const Matrix m = corrected(godot_perspective(75.0f, 16.0f / 9.0f, 0.05f, 4000.0f), true);
	// The corrected matrix, worked by hand: m[2][2] = n / (f - n), m[3][2] = n f / (f - n).
	CHECK_NEAR(m.m[2][2], 0.05 / 3999.95, 2e-7); // the difference of two floats near 1: one ulp of error
	CHECK_NEAR(m.m[3][2], 0.05 * 4000.0 / 3999.95, 1e-6);
	CHECK_NEAR(m.m[2][3], -1.0, 0.0);
	CHECK(m.m[1][1] < 0.0f); // the Y flip
	// Projection::get_z_near() = (m33 + m32) / (m23 + m22), get_z_far() = (m33 - m32) / (m23 - m22),
	// get_aspect() = m11 / m00: what the addon sent to Streamline before.
	const float old_near = (m.m[3][3] + m.m[3][2]) / (m.m[2][3] + m.m[2][2]);
	const float old_far = (m.m[3][3] - m.m[3][2]) / (m.m[2][3] - m.m[2][2]);
	const float old_aspect = m.m[1][1] / m.m[0][0];
	CHECK(old_near < 0.0f); // -0.05
	CHECK_NEAR(old_far, 0.05, 1e-4); // "far" equal to the near distance
	CHECK(old_aspect < 0.0f); // -16/9
	// The helper recovers the camera's values.
	const CameraConstants c = camera_constants(m.m);
	CHECK_NEAR(c.z_near, 0.05, 1e-6);
	CHECK_NEAR(c.z_far, 4000.0, 40.0); // floats keep a far plane 80 000 x the near distance to about 1 %
	CHECK_NEAR(c.fov_y, 75.0 * PI / 180.0, 1e-5);
	CHECK_NEAR(c.aspect, 16.0 / 9.0, 1e-5);
	CHECK(!c.orthographic);
}

TEST(camera_constants_recover_perspective_cameras) {
	struct Case {
		float fov, aspect, z_near, z_far;
	};
	const Case cases[] = {
		{ 75.0f, 16.0f / 9.0f, 0.05f, 4000.0f },
		{ 60.0f, 4.0f / 3.0f, 0.1f, 100.0f },
		{ 90.0f, 21.0f / 9.0f, 0.5f, 2000.0f },
		{ 30.0f, 1.0f, 1.0f, 50.0f },
		{ 110.0f, 32.0f / 9.0f, 0.01f, 500.0f },
		{ 45.0f, 9.0f / 16.0f, 0.2f, 10000.0f }, // portrait
	};
	for (const Case &k : cases) {
		for (int flip = 0; flip < 2; ++flip) {
			const Matrix m = corrected(godot_perspective(k.fov, k.aspect, k.z_near, k.z_far), flip != 0);
			const CameraConstants c = camera_constants(m.m);
			CHECK_NEAR(c.z_near, k.z_near, k.z_near * 1e-4);
			// The far plane sits in m[2][2] = n / (f - n): its relative error in floats grows with f / n.
			CHECK_NEAR(c.z_far, k.z_far, k.z_far * (2e-7 * k.z_far / k.z_near + 1e-5));
			CHECK_NEAR(c.fov_y, k.fov * PI / 180.0f, 1e-5);
			CHECK_NEAR(c.aspect, k.aspect, k.aspect * 1e-5);
			CHECK(!c.orthographic);
			CHECK(c.z_near > 0.0f && c.z_far > c.z_near);
		}
	}
	// The TAA jitter Godot folds into the matrix does not change any of them.
	const Matrix jittered = corrected(godot_perspective(75.0f, 16.0f / 9.0f, 0.05f, 4000.0f), true, 0.0007f, -0.0011f);
	const CameraConstants c = camera_constants(jittered.m);
	CHECK_NEAR(c.z_near, 0.05, 1e-6);
	CHECK_NEAR(c.aspect, 16.0 / 9.0, 1e-5);
	CHECK_NEAR(c.fov_y, 75.0 * PI / 180.0, 1e-3); // the jitter tilts the frustum by a fraction of a pixel
}

TEST(camera_constants_handle_an_unbounded_far_plane) {
	// A far plane beyond what floats keep: (f + n) / (f - n) rounds to 1, so m[2][2] is exactly 0, the
	// matrix of an infinite far plane.
	Matrix m = corrected(godot_perspective(70.0f, 1.5f, 0.05f, 1.0e9f), true);
	CHECK_NEAR(m.m[2][2], 0.0, 0.0);
	CameraConstants c = camera_constants(m.m);
	CHECK_NEAR(c.z_near, 0.05, 1e-6);
	CHECK_EQ(c.z_far, CAMERA_FAR_UNBOUNDED);
	CHECK(std::isfinite(c.z_far));
	// A slightly negative m[2][2] from rounding is no far plane either (never a negative distance).
	m.m[2][2] = -1.0e-9f;
	c = camera_constants(m.m);
	CHECK_EQ(c.z_far, CAMERA_FAR_UNBOUNDED);
	CHECK(c.z_near > 0.0f);
}

TEST(camera_constants_recover_orthographic_cameras) {
	// Camera3D orthogonal, size 10 (height), 16:9, near 0.05, far 100.
	const float half_h = 5.0f;
	const float half_w = half_h * 16.0f / 9.0f;
	for (int flip = 0; flip < 2; ++flip) {
		const Matrix m = corrected(godot_orthogonal(-half_w, half_w, -half_h, half_h, 0.05f, 100.0f), flip != 0);
		const CameraConstants c = camera_constants(m.m);
		CHECK(c.orthographic);
		CHECK_NEAR(c.z_near, 0.05, 1e-4);
		CHECK_NEAR(c.z_far, 100.0, 1e-3);
		CHECK_NEAR(c.aspect, 16.0 / 9.0, 1e-5);
		CHECK_NEAR(c.fov_y, 0.0, 0.0);
	}
}

TEST(camera_constants_asymmetric_frustum_keeps_the_full_vertical_angle) {
	// Camera3D frustum mode with an offset: the top and bottom angles differ; their sum is the field of view.
	const float z_near = 0.1f;
	const Matrix m = corrected(godot_frustum(-0.2f, 0.2f, -0.05f, 0.15f, z_near, 300.0f), true);
	const CameraConstants c = camera_constants(m.m);
	CHECK_NEAR(c.z_near, 0.1, 1e-5);
	CHECK_NEAR(c.z_far, 300.0, 0.5);
	CHECK_NEAR(c.fov_y, std::atan(0.15f / z_near) + std::atan(0.05f / z_near), 1e-5);
	CHECK_NEAR(c.aspect, 0.4 / 0.2, 1e-5);
}

TEST(camera_axes_are_normalised) {
	const float scaled[3] = { 0.0f, 3.0f, 4.0f }; // a camera node scaled by 5
	float out[3] = {};
	normalized_axis(scaled, out);
	CHECK_NEAR(out[0], 0.0, 0.0);
	CHECK_NEAR(out[1], 0.6, 1e-6);
	CHECK_NEAR(out[2], 0.8, 1e-6);
	const float unit[3] = { -1.0f, 0.0f, 0.0f };
	normalized_axis(unit, out);
	CHECK_NEAR(out[0], -1.0, 0.0);
	const float zero[3] = { 0.0f, 0.0f, 0.0f }; // degenerate: copied, never NaN
	normalized_axis(zero, out);
	CHECK(out[0] == 0.0f && out[1] == 0.0f && out[2] == 0.0f);
}
