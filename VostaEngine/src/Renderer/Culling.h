#pragma once

#include <glm.hpp>

namespace ve {

// Six unnormalized half-spaces, signed inside-positive.
struct Frustum {
	glm::vec4 planes[6];
	bool valid = false;
};

inline Frustum makeFrustum(const glm::mat4& viewProj) {
	Frustum f;
	glm::vec4 r[4];
	for (int i = 0; i < 4; ++i)
		r[i] = glm::vec4(viewProj[0][i], viewProj[1][i], viewProj[2][i], viewProj[3][i]);

	f.planes[0] = r[3] + r[0];
	f.planes[1] = r[3] - r[0];
	f.planes[2] = r[3] + r[1];
	f.planes[3] = r[3] - r[1];
	// 0..1 reversed depth (Projection.h): near is z = w, far is z = 0.
	f.planes[4] = r[3] - r[2];
	f.planes[5] = r[2];
	f.valid = true;
	return f;
}

// `extent` is a half-size in the same axes as `center`; conservative per plane.
inline bool intersects(const Frustum& f, const glm::vec3& center, const glm::vec3& extent) {
	if (!f.valid) return true;
	const glm::vec3 e = glm::abs(extent);
	for (int i = 0; i < 6; ++i) {
		const glm::vec4& p = f.planes[i];
		const glm::vec3 n(p);
		const float radius = glm::dot(glm::abs(n), e);
		if (glm::dot(n, center) + p.w + radius < 0.0f)
			return false;
	}
	return true;
}

}
