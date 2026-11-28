#include "vepch.h"
#include "SoftBodyCollisionAsset.h"

#include "Core/AssetConfig.h"
#include "Core/Log.h"
#include "Core/ResourceManager.h"
#include "Scene/Archive.h"

#include <algorithm>
#include <cmath>

namespace ve {

	namespace {

		constexpr const char* kTokenV1 = "softbodycollision1";
		constexpr const char* kTokenV2 = "softbodycollision2";
		// Sanity caps for a hand-written or corrupt file: the box builder tops out
		// at 729 nodes, and a custom lattice has no reason to exceed this.
		constexpr int32_t kMaxLatticeNodes = 1 << 20;
		constexpr int32_t kMaxLatticeBeams = 1 << 22;
		constexpr int32_t kMaxLatticeTriangles = 1 << 22;
		constexpr int32_t kMaxLatticeGroups = 4096;
		constexpr int32_t kMaxLatticeWheels = 64;

		// The layout every version shares. Later fields are appended by the
		// version-specific readers so a v1 file stays loadable.
		bool readLatticeCore(BinaryArchive& ar, SoftBodyLatticeSpec& spec) {
			ar >> spec.halfExtents;
			int32_t divisions = 0;
			ar >> divisions;
			ar >> spec.wheelInset;
			spec.divisions = divisions;

			int32_t nodeCount = 0;
			ar >> nodeCount;
			if (!ar.isGood() || nodeCount <= 0 || nodeCount > kMaxLatticeNodes)
				return false;
			spec.nodes.resize(static_cast<size_t>(nodeCount));
			for (glm::vec3& p : spec.nodes)
				ar >> p;

			int32_t beamCount = 0;
			ar >> beamCount;
			if (!ar.isGood() || beamCount <= 0 || beamCount > kMaxLatticeBeams)
				return false;
			spec.beams.resize(static_cast<size_t>(beamCount));
			for (SoftBodyLatticeSpec::Beam& beam : spec.beams) {
				int32_t a = 0, b = 0;
				ar >> a >> b;
				beam.a = static_cast<uint32_t>(a);
				beam.b = static_cast<uint32_t>(b);
			}

			for (int i = 0; i < 4; ++i) {
				int32_t idx = 0;
				ar >> idx;
				spec.frameNodes[i] = static_cast<uint32_t>(idx);
			}

			int32_t wheelCount = 0;
			ar >> wheelCount;
			if (!ar.isGood() || wheelCount < 0 || wheelCount > kMaxLatticeWheels)
				return false;
			spec.wheels.resize(static_cast<size_t>(wheelCount));
			for (SoftBodyLatticeSpec::WheelAnchor& wheel : spec.wheels) {
				ar >> wheel.hub;
				for (int i = 0; i < 4; ++i) {
					int32_t idx = 0;
					ar >> idx;
					wheel.nodes[i] = static_cast<uint32_t>(idx);
				}
			}
			return true;
		}

		// Version 2 appends contact data: per-node radius and part group, per-beam
		// strength scale and group, group strengths, and the collision surface.
		bool readSurface(BinaryArchive& ar, SoftBodyLatticeSpec& spec) {
			const size_t nodeCount = spec.nodes.size();

			int32_t radiusCount = 0;
			ar >> radiusCount;
			if (!ar.isGood() || radiusCount < 0 ||
				(radiusCount != 0 && static_cast<size_t>(radiusCount) != nodeCount))
				return false;
			spec.nodeRadius.assign(static_cast<size_t>(radiusCount), 0.0f);
			for (float& radius : spec.nodeRadius)
				ar >> radius;

			int32_t groupCount = 0;
			ar >> groupCount;
			if (!ar.isGood() || groupCount < 0 ||
				(groupCount != 0 && static_cast<size_t>(groupCount) != nodeCount))
				return false;
			spec.nodeGroup.assign(static_cast<size_t>(groupCount), 0);
			for (uint16_t& group : spec.nodeGroup) {
				int32_t value = 0;
				ar >> value;
				group = static_cast<uint16_t>(std::clamp(value, 0, 65535));
			}

			for (SoftBodyLatticeSpec::Beam& beam : spec.beams) {
				ar >> beam.strengthScale;
				int32_t group = 0;
				ar >> group;
				beam.group = static_cast<uint16_t>(std::clamp(group, 0, 65535));
			}

			int32_t strengthCount = 0;
			ar >> strengthCount;
			if (!ar.isGood() || strengthCount < 0 || strengthCount > kMaxLatticeGroups)
				return false;
			spec.groupStrength.resize(static_cast<size_t>(strengthCount));
			for (float& strength : spec.groupStrength)
				ar >> strength;

			int32_t triangleCount = 0;
			ar >> triangleCount;
			if (!ar.isGood() || triangleCount < 0 || triangleCount > kMaxLatticeTriangles)
				return false;
			spec.triangles.resize(static_cast<size_t>(triangleCount));
			for (SoftBodyLatticeSpec::Triangle& triangle : spec.triangles) {
				int32_t a = 0, b = 0, c = 0, group = 0;
				ar >> a >> b >> c >> group;
				triangle.a = static_cast<uint32_t>(a);
				triangle.b = static_cast<uint32_t>(b);
				triangle.c = static_cast<uint32_t>(c);
				triangle.group = static_cast<uint16_t>(std::clamp(group, 0, 65535));
			}

			return ar.isGood();
		}

		bool validate(const SoftBodyLatticeSpec& spec) {
			// Every index must land inside the node array: a bad asset is a load
			// error, never a solver crash.
			const size_t count = spec.nodes.size();
			for (const SoftBodyLatticeSpec::Beam& beam : spec.beams) {
				if (beam.a >= count || beam.b >= count)
					return false;
			}
			for (int i = 0; i < 4; ++i) {
				if (spec.frameNodes[i] >= count)
					return false;
			}
			for (const SoftBodyLatticeSpec::WheelAnchor& wheel : spec.wheels) {
				for (int i = 0; i < 4; ++i) {
					if (wheel.nodes[i] >= count)
						return false;
				}
			}
			for (const SoftBodyLatticeSpec::Triangle& triangle : spec.triangles) {
				if (triangle.a >= count || triangle.b >= count || triangle.c >= count)
					return false;
			}
			return true;
		}

		void writeLattice(BinaryArchive& ar, const SoftBodyLatticeSpec& spec) {
			ar << spec.halfExtents;
			ar << static_cast<int32_t>(spec.divisions);
			ar << spec.wheelInset;

			ar << static_cast<int32_t>(spec.nodes.size());
			for (const glm::vec3& p : spec.nodes)
				ar << p;

			ar << static_cast<int32_t>(spec.beams.size());
			for (const SoftBodyLatticeSpec::Beam& beam : spec.beams) {
				ar << static_cast<int32_t>(beam.a);
				ar << static_cast<int32_t>(beam.b);
			}

			for (int i = 0; i < 4; ++i)
				ar << static_cast<int32_t>(spec.frameNodes[i]);

			ar << static_cast<int32_t>(spec.wheels.size());
			for (const SoftBodyLatticeSpec::WheelAnchor& wheel : spec.wheels) {
				ar << wheel.hub;
				for (int i = 0; i < 4; ++i)
					ar << static_cast<int32_t>(wheel.nodes[i]);
			}

			ar << static_cast<int32_t>(spec.nodeRadius.size());
			for (float radius : spec.nodeRadius)
				ar << radius;

			ar << static_cast<int32_t>(spec.nodeGroup.size());
			for (uint16_t group : spec.nodeGroup)
				ar << static_cast<int32_t>(group);

			for (const SoftBodyLatticeSpec::Beam& beam : spec.beams) {
				ar << beam.strengthScale;
				ar << static_cast<int32_t>(beam.group);
			}

			ar << static_cast<int32_t>(spec.groupStrength.size());
			for (float strength : spec.groupStrength)
				ar << strength;

			ar << static_cast<int32_t>(spec.triangles.size());
			for (const SoftBodyLatticeSpec::Triangle& triangle : spec.triangles) {
				ar << static_cast<int32_t>(triangle.a);
				ar << static_cast<int32_t>(triangle.b);
				ar << static_cast<int32_t>(triangle.c);
				ar << static_cast<int32_t>(triangle.group);
			}
		}

		Ref<SoftBodyCollisionAsset> loadAsset(const std::string& path) {
			BinaryArchive ar(toAbsolute(path), ArchiveMode::read);
			if (!ar.isGood()) {
				VE_CORE_ERROR_PRINT("SoftBodyCollisionAsset: cannot open %s", path.c_str());
				return nullptr;
			}

			std::string token;
			ar >> token;
			const bool v2 = token == kTokenV2;
			if (!v2 && token != kTokenV1) {
				VE_CORE_ERROR_PRINT("SoftBodyCollisionAsset: %s is not a collision lattice (token='%s')",
									path.c_str(), token.c_str());
				return nullptr;
			}

			auto asset = CreateRef<SoftBodyCollisionAsset>();
			ar >> asset->sourceMesh;
			SoftBodyLatticeSpec& spec = asset->lattice;
			if (!readLatticeCore(ar, spec) || (v2 && !readSurface(ar, spec))) {
				VE_CORE_ERROR_PRINT("SoftBodyCollisionAsset: invalid lattice in %s", path.c_str());
				return nullptr;
			}
			if (!validate(spec)) {
				VE_CORE_ERROR_PRINT("SoftBodyCollisionAsset: out-of-range index in %s", path.c_str());
				return nullptr;
			}
			if (!v2) {
				// A v1 lattice carries no collision surface. Regenerating it in the
				// editor fills one in; until then the solver disables car-car
				// contact for this body rather than guessing a shape.
				VE_CORE_WARN_PRINT("SoftBodyCollisionAsset: %s is a v1 lattice with no collision "
								   "triangles; regenerate it to enable car-car contact.",
								   path.c_str());
			}
			return asset;
		}

	}

	SoftBodyLatticeSpec buildBoxLattice(const glm::vec3& halfExtents, int divisions,
										float wheelInset) {
		SoftBodyLatticeSpec spec;
		const glm::vec3 half = glm::max(halfExtents, glm::vec3(0.01f));
		const int div = std::clamp(divisions, 1, kMaxSoftBodyDivisions);
		spec.halfExtents = half;
		spec.divisions = div;
		spec.wheelInset = wheelInset;

		const int n = div + 1;
		const glm::vec3 spacing = (half * 2.0f) / static_cast<float>(div);
		const glm::vec3 origin = -half;

		const auto index = [n](int i, int j, int k) {
			return static_cast<uint32_t>((k * n + j) * n + i);
		};

		const size_t nodeCount = static_cast<size_t>(n) * n * n;
		spec.nodes.reserve(nodeCount);
		for (int k = 0; k < n; ++k) {
			for (int j = 0; j < n; ++j) {
				for (int i = 0; i < n; ++i) {
					spec.nodes.push_back(origin + glm::vec3(static_cast<float>(i),
						static_cast<float>(j), static_cast<float>(k)) * spacing);
				}
			}
		}
		// The box is one part: every node inherits the component's contact radius
		// and the chassis group.
		spec.nodeRadius.assign(nodeCount, 0.0f);
		spec.nodeGroup.assign(nodeCount, 0);

		// Both endpoints must be inside the lattice: some diagonal calls pass
		// i+1 or j+1 as the FIRST index, so checking only the second one would
		// wrap around a row or read past the last node.
		const auto addBeam = [&](int i0, int j0, int k0, int i1, int j1, int k1) {
			if (i0 >= n || j0 >= n || k0 >= n || i1 >= n || j1 >= n || k1 >= n)
				return;
			spec.beams.push_back({ index(i0, j0, k0), index(i1, j1, k1) });
		};

		// Three axis beams plus six face diagonals per cell: enough shear
		// stiffness for a frame without the cost of a full cell's diagonals.
		for (int k = 0; k < n; ++k) {
			for (int j = 0; j < n; ++j) {
				for (int i = 0; i < n; ++i) {
					addBeam(i, j, k, i + 1, j, k);
					addBeam(i, j, k, i, j + 1, k);
					addBeam(i, j, k, i, j, k + 1);
					addBeam(i, j, k, i + 1, j + 1, k);
					addBeam(i + 1, j, k, i, j + 1, k);
					addBeam(i, j, k, i + 1, j, k + 1);
					addBeam(i + 1, j, k, i, j, k + 1);
					addBeam(i, j, k, i, j + 1, k + 1);
					addBeam(i, j + 1, k, i, j, k + 1);
				}
			}
		}

		// Collision surface: the outer cell faces, two triangles each. The
		// solver tests a sphere against the closest point, so the winding does
		// not affect the response.
		const auto addQuad = [&spec](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
			spec.triangles.push_back({ a, b, c, 0 });
			spec.triangles.push_back({ a, c, d, 0 });
		};
		spec.triangles.reserve(static_cast<size_t>(12) * (n - 1) * (n - 1));
		for (int j = 0; j + 1 < n; ++j) {
			for (int k = 0; k + 1 < n; ++k) {
				addQuad(index(0, j, k), index(0, j, k + 1),
						index(0, j + 1, k + 1), index(0, j + 1, k));
				addQuad(index(n - 1, j, k), index(n - 1, j + 1, k),
						index(n - 1, j + 1, k + 1), index(n - 1, j, k + 1));
			}
		}
		for (int i = 0; i + 1 < n; ++i) {
			for (int k = 0; k + 1 < n; ++k) {
				addQuad(index(i, 0, k), index(i + 1, 0, k),
						index(i + 1, 0, k + 1), index(i, 0, k + 1));
				addQuad(index(i, n - 1, k), index(i, n - 1, k + 1),
						index(i + 1, n - 1, k + 1), index(i + 1, n - 1, k));
			}
		}
		for (int i = 0; i + 1 < n; ++i) {
			for (int j = 0; j + 1 < n; ++j) {
				addQuad(index(i, j, 0), index(i, j + 1, 0),
						index(i + 1, j + 1, 0), index(i + 1, j, 0));
				addQuad(index(i, j, n - 1), index(i + 1, j, n - 1),
						index(i + 1, j + 1, n - 1), index(i, j + 1, n - 1));
			}
		}

		// Chassis frame from the outermost face-centre nodes: the full
		// half-extent on each axis gives long lever arms, so node jitter does
		// not tilt the frame. Local -Z is forward (engine camera convention).
		const int mid = n / 2;
		spec.frameNodes[0] = index(mid, mid, mid);   // centre
		spec.frameNodes[1] = index(n - 1, mid, mid); // +X face: right
		spec.frameNodes[2] = index(mid, n - 1, mid); // +Y face: up reference
		spec.frameNodes[3] = index(mid, mid, 0);     // -Z face: forward

		// Four wheel hubs at the bottom corners, each bound to the 2x2 bottom
		// patch nearest the hub rather than the global nearest four nodes (those
		// land on an end face, so one corner node carries most of the wheel).
		const float inset = std::clamp(wheelInset, 0.0f, std::min(half.x, half.z) * 0.9f);
		const glm::vec3 corners[4] = {
			glm::vec3(-(half.x - inset), -half.y, -(half.z - inset)),
			glm::vec3(half.x - inset, -half.y, -(half.z - inset)),
			glm::vec3(-(half.x - inset), -half.y, half.z - inset),
			glm::vec3(half.x - inset, -half.y, half.z - inset),
		};

		spec.wheels.reserve(4);
		for (const glm::vec3& corner : corners) {
			const auto twoNearest = [n](float local, float lo, float gap,
										int& first, int& second) {
				const float raw = (local - lo) / gap;
				first = std::clamp(static_cast<int>(std::floor(raw)), 0, n - 2);
				second = first + 1;
			};
			int xi0, xi1, zi0, zi1;
			twoNearest(corner.x, -half.x, spacing.x, xi0, xi1);
			twoNearest(corner.z, -half.z, spacing.z, zi0, zi1);
			const int bind[4][2] = {
				{ xi0, zi0 }, { xi1, zi0 }, { xi0, zi1 }, { xi1, zi1 }
			};

			SoftBodyLatticeSpec::WheelAnchor wheel;
			wheel.hub = corner;
			for (int i = 0; i < 4; ++i)
				wheel.nodes[i] = index(bind[i][0], 0, bind[i][1]);
			spec.wheels.push_back(wheel);
		}

		return spec;
	}

	Ref<SoftBodyCollisionAsset> SoftBodyCollisionAsset::create(const std::string& path) {
		return loadAsset(path);
	}

	void SoftBodyCollisionAsset::refreshFromFile(const std::string& path) {
		const AssetHandle handle = ResourceManager::find<SoftBodyCollisionAsset>(path);
		if (!handle.isValid())
			return;

		Ref<SoftBodyCollisionAsset> asset = ResourceManager::get<SoftBodyCollisionAsset>(handle);
		if (!asset)
			return;

		Ref<SoftBodyCollisionAsset> fresh = loadAsset(path);
		if (!fresh)
			return;

		asset->lattice = std::move(fresh->lattice);
		asset->sourceMesh = std::move(fresh->sourceMesh);
		asset->revision++;
	}

	bool SoftBodyCollisionAsset::saveToAsset(const SoftBodyLatticeSpec& lattice,
											 const std::string& sourceMesh,
											 const std::string& filePath) {
		BinaryArchive ar(toAbsolute(filePath), ArchiveMode::write);
		if (!ar.isGood()) {
			VE_CORE_ERROR_PRINT("SoftBodyCollisionAsset: cannot write %s", filePath.c_str());
			return false;
		}

		ar << std::string(kTokenV2);
		ar << sourceMesh;
		writeLattice(ar, lattice);
		ar.flush();
		return ar.isGood();
	}

}
