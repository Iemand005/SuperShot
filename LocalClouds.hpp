#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#include <glm/glm.hpp>

#include <Object.hpp>
#include <Primitives.hpp>
#include <Scene.hpp>

// A bounded, Minetest-like cloud layer. The grid stays in world space while
// the noise pattern wraps by one cell at a time; the root transform supplies
// the fractional part of the drift so the motion remains smooth.
class LocalClouds {
public:
	struct Settings {
		float cellSize = 4.0f;
		float density = 0.42f;
		float thickness = 2.0f;
		float opacity = 0.66f;
		float fadeWidth = 80.0f;
		glm::vec2 speed{1.5f, -0.75f};
		glm::vec3 color{0.92f, 0.94f, 1.0f};
		uint32_t seed = 0x51F15EEDu;
	};

	void Create(fe::Scene& scene, const glm::vec2& minXZ, const glm::vec2& maxXZ,
		float height, const Settings& settings) {
		if (root_) return;
		const glm::vec2 minBound = glm::min(minXZ, maxXZ);
		const glm::vec2 maxBound = glm::max(minXZ, maxXZ);
		if (maxBound.x <= minBound.x || maxBound.y <= minBound.y) return;

		settings_ = settings;
		settings_.cellSize = std::max(0.25f, settings_.cellSize);
		settings_.density = glm::clamp(settings_.density, 0.0f, 1.0f);
		settings_.thickness = std::max(0.01f, settings_.thickness);
		settings_.opacity = glm::clamp(settings_.opacity, 0.0f, 1.0f);
		settings_.fadeWidth = std::max(settings_.cellSize, settings_.fadeWidth);
		min_ = minBound;
		max_ = maxBound;
		center_ = (min_ + max_) * 0.5f;
		height_ = height;
		elapsed_ = 0.0;

		root_ = std::make_shared<fe::Object>();
		root_->name = "LocalClouds";
		root_->color = settings_.color;
		root_->isStatic = true;
		const glm::vec2 halfExtent = (max_ - min_) * 0.5f;
		root_->boundingRadius = std::sqrt(halfExtent.x * halfExtent.x + halfExtent.y * halfExtent.y)
			+ settings_.cellSize + settings_.thickness;
		root_->boundingCenterOffset = glm::vec3(0.0f);

		Rebuild(0, 0);
		root_->SetPosition({center_.x, height_, center_.y});
		scene.AddObject(root_);
	}

	void Update(float dt) {
		if (!root_) return;
		elapsed_ += std::max(0.0f, dt);
		const glm::vec2 drift = settings_.speed * static_cast<float>(elapsed_);
		const int64_t shiftX = static_cast<int64_t>(std::floor(drift.x / settings_.cellSize));
		const int64_t shiftZ = static_cast<int64_t>(std::floor(drift.y / settings_.cellSize));
		if (shiftX != shiftX_ || shiftZ != shiftZ_) Rebuild(shiftX, shiftZ);

		const glm::vec2 shift(static_cast<float>(shiftX_), static_cast<float>(shiftZ_));
		const glm::vec2 fraction = drift - shift * settings_.cellSize;
		root_->SetPosition({center_.x + fraction.x, height_, center_.y + fraction.y});
	}

private:
	static constexpr int kFadeBands = 32;
	static constexpr float kBlockScale = 1.0f;

	struct Batch {
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
	};

	Settings settings_{};
	glm::vec2 min_{0.0f}, max_{0.0f}, center_{0.0f};
	float height_ = 0.0f;
	double elapsed_ = 0.0;
	int64_t shiftX_ = 0, shiftZ_ = 0;
	std::shared_ptr<fe::Object> root_;

	static uint32_t Hash(int x, int z, uint32_t seed) {
		uint32_t h = static_cast<uint32_t>(x) * 0x9E3779B1u;
		h ^= static_cast<uint32_t>(z) * 0x85EBCA6Bu;
		h ^= seed + 0xC2B2AE35u;
		h ^= h >> 16;
		h *= 0x7FEB352Du;
		h ^= h >> 15;
		h *= 0x846CA68Bu;
		h ^= h >> 16;
		return h;
	}

	static float Hash01(int x, int z, uint32_t seed) {
		return static_cast<float>(Hash(x, z, seed) & 0x00FFFFFFu) / 16777215.0f;
	}

	static float ValueNoise(float x, float z, uint32_t seed) {
		const float xFloor = std::floor(x), zFloor = std::floor(z);
		const int x0 = static_cast<int>(xFloor), z0 = static_cast<int>(zFloor);
		const float tx = x - xFloor, tz = z - zFloor;
		const float u = tx * tx * (3.0f - 2.0f * tx);
		const float v = tz * tz * (3.0f - 2.0f * tz);
		const float a = Hash01(x0, z0, seed), b = Hash01(x0 + 1, z0, seed);
		const float c = Hash01(x0, z0 + 1, seed), d = Hash01(x0 + 1, z0 + 1, seed);
		const float lower = a + (b - a) * u;
		const float upper = c + (d - c) * u;
		return lower + (upper - lower) * v;
	}

	float CloudNoise(float x, float z) const {
		const float scale = settings_.cellSize * 4.0f;
		const float broad = ValueNoise(x / scale, z / scale, settings_.seed);
		const float detail = ValueNoise(x / (scale * 0.5f) + 31.7f,
			z / (scale * 0.5f) - 19.2f, settings_.seed + 0x9E3779B9u);
		const float fine = ValueNoise(x / (scale * 0.25f) - 7.3f,
			z / (scale * 0.25f) + 13.1f, settings_.seed + 0x85EBCA6Bu);
		return broad * 0.65f + detail * 0.25f + fine * 0.10f;
	}

	static fe::ImageData MakeWhiteImage() {
		fe::ImageData image;
		image.width = 1;
		image.height = 1;
		image.channels = 4;
		image.pixels = {255, 255, 255, 255};
		return image;
	}

	static void AppendCube(std::vector<fe::Vertex>& vertices, std::vector<unsigned int>& indices,
		const glm::vec3& position, const glm::vec3& scale, unsigned int faceMask) {
		static const fe::Mesh<> faces[6] = {
			fe::Primitives::GenerateCube({fe::PlaneDirection::Front}, 1.0f),
			fe::Primitives::GenerateCube({fe::PlaneDirection::Back}, 1.0f),
			fe::Primitives::GenerateCube({fe::PlaneDirection::Right}, 1.0f),
			fe::Primitives::GenerateCube({fe::PlaneDirection::Left}, 1.0f),
			fe::Primitives::GenerateCube({fe::PlaneDirection::Top}, 1.0f),
			fe::Primitives::GenerateCube({fe::PlaneDirection::Bottom}, 1.0f)
		};
		for (unsigned int face = 0; face < 6; ++face) {
			if ((faceMask & (1u << face)) == 0) continue;
			const auto& source = faces[face];
			const unsigned int offset = static_cast<unsigned int>(vertices.size());
			for (auto vertex : source.vertices) {
				vertex.position = position + vertex.position * scale;
				vertices.push_back(vertex);
			}
			for (unsigned int index : source.indices) indices.push_back(index + offset);
		}
	}

	float FadeAlpha(float x, float z) const {
		// Check the whole interval for which this cube can be translated before
		// the next wrap. This prevents a translucent cube from crossing the margin.
		const float halfBlock = settings_.cellSize * kBlockScale * 0.5f;
		const float travel = settings_.cellSize;
		const float left = x - halfBlock - min_.x;
		const float right = max_.x - (x + travel + halfBlock);
		const float back = z - halfBlock - min_.y;
		const float front = max_.y - (z + travel + halfBlock);
		const float distance = std::min({left, right, back, front});
		if (distance <= 0.0f) return 0.0f;
		return glm::clamp(distance / settings_.fadeWidth, 0.0f, 1.0f);
	}

	void Rebuild(int64_t shiftX, int64_t shiftZ) {
		shiftX_ = shiftX;
		shiftZ_ = shiftZ;
		if (!root_) return;
		root_->meshes.clear();

		std::array<Batch, kFadeBands> batches{};
		const float cellSize = settings_.cellSize;
		const float blockSize = cellSize * kBlockScale;
		const int minIX = static_cast<int>(std::floor(min_.x / cellSize)) - 2;
		const int maxIX = static_cast<int>(std::ceil(max_.x / cellSize)) + 2;
		const int minIZ = static_cast<int>(std::floor(min_.y / cellSize)) - 2;
		const int maxIZ = static_cast<int>(std::ceil(max_.y / cellSize)) + 2;
		const float sampleOffsetX = static_cast<float>(shiftX) * cellSize;
		const float sampleOffsetZ = static_cast<float>(shiftZ) * cellSize;
		const float threshold = 1.0f - settings_.density;
		const size_t gridWidth = static_cast<size_t>(maxIX - minIX + 1);
		const size_t gridHeight = static_cast<size_t>(maxIZ - minIZ + 1);
		std::vector<int> cellBands(gridWidth * gridHeight, -1);
		auto cellIndex = [&](int ix, int iz) -> size_t {
			return static_cast<size_t>(iz - minIZ) * gridWidth + static_cast<size_t>(ix - minIX);
		};

		// First determine the occupied cells so shared faces can be removed.
		for (int iz = minIZ; iz <= maxIZ; ++iz) {
			const float z = (static_cast<float>(iz) + 0.5f) * cellSize;
			for (int ix = minIX; ix <= maxIX; ++ix) {
				const float x = (static_cast<float>(ix) + 0.5f) * cellSize;
				const float noise = CloudNoise(x - sampleOffsetX, z - sampleOffsetZ);
				if (noise < threshold) continue;
				const float boundaryAlpha = FadeAlpha(x, z);
				if (boundaryAlpha <= 0.0f) continue;
				const int band = std::clamp(
					static_cast<int>(std::ceil(boundaryAlpha * kFadeBands)) - 1, 0, kFadeBands - 1);
				cellBands[cellIndex(ix, iz)] = band;
			}
		}

		auto isOccupied = [&](int ix, int iz) -> bool {
			if (ix < minIX || ix > maxIX || iz < minIZ || iz > maxIZ) return false;
			return cellBands[cellIndex(ix, iz)] >= 0;
		};
		// Match the actual GenerateCube transforms: Front=-Z, Back=+Z,
		// Right=-X, Left=+X. Top and Bottom do not have horizontal neighbors.
		static const int neighborOffsets[6][2] = {
			{0, -1}, {0, 1}, {-1, 0}, {1, 0}, {0, 0}, {0, 0}
		};

		// Emit only faces bordering empty space. The layer has one vertical cell,
		// so its top and bottom faces are always exposed.
		for (int iz = minIZ; iz <= maxIZ; ++iz) {
			const float z = (static_cast<float>(iz) + 0.5f) * cellSize;
			for (int ix = minIX; ix <= maxIX; ++ix) {
				const int band = cellBands[cellIndex(ix, iz)];
				if (band < 0) continue;
				unsigned int faceMask = 0;
				for (unsigned int face = 0; face < 6; ++face) {
					if (face >= 4 || !isOccupied(ix + neighborOffsets[face][0], iz + neighborOffsets[face][1]))
						faceMask |= 1u << face;
				}
				const float x = (static_cast<float>(ix) + 0.5f) * cellSize;
				auto& batch = batches[band];
				AppendCube(batch.vertices, batch.indices,
					{x - center_.x, 0.0f, z - center_.y}, {blockSize, settings_.thickness, blockSize}, faceMask);
			}
		}

		const fe::ImageData white = MakeWhiteImage();
		for (size_t i = 0; i < batches.size(); ++i) {
			if (batches[i].vertices.empty()) continue;
			fe::Mesh<> mesh(std::move(batches[i].vertices), std::move(batches[i].indices));
			mesh.loadTexture(white, fe::TextureScaling::Nearest);
			const float alpha = static_cast<float>(i + 1) / static_cast<float>(kFadeBands) * settings_.opacity;
			if (alpha <= 0.0f) continue;
			// Negative alpha is the cloud-only unlit flag in the fragment shaders.
			// Its magnitude remains the opacity used for blending and fading.
			mesh.SetColor({1.0f, 1.0f, 1.0f, -alpha});
			mesh.SetHasTransparency(true);
			root_->PushMesh(std::move(mesh));
		}
	}
};
