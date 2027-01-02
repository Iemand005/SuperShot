#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <deque>
#include <exception>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <EditableGame.hpp>
#include <Object.hpp>
#include <Character.hpp>
#include <Primitives.hpp>
#include <ImageLoader.hpp>
#include <components/TunnelGenerator.hpp>
#include <xr/OpenXR.hpp>
#include <audio/Audio.hpp>
#include <Random.hpp>
#include <Log.hpp>

#include "ChunkManager.hpp"
#include "HandModel.hpp"
#include "LocalClouds.hpp"
#ifdef FE_HAS_VULKAN
#include "ChunkMesher.hpp"
#include "ChunkBatcher.hpp"
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

#if defined(__ANDROID__)
#include <GLES3/gl31.h>
#include <GLES3/gl3ext.h>
#elif defined(__EMSCRIPTEN__)
#include <GLES3/gl3.h>
#else
#include <glad/glad.h>
#endif

class SuperFlight : public fe::EditableGame {
	static constexpr float skyMargin_ = 800.0f;
	enum class TargetZone { OuterRing, MiddleRing, InnerCircle };
	struct TargetZoneInfo { TargetZone zone; float innerRadius, outerRadius; size_t meshIndex; };
	struct FadeState { float fadeRemaining = 0.0f, alpha = 1.0f; bool fading = false; };
	struct Shockwave { glm::vec3 worldPos{0.0f}; double startTime = 0.0; };

	struct HandRig {
		std::shared_ptr<fe::Object> cube;
		float scale = 1.0f;
		bool touching = false, hasPrev = false;
		glm::vec3 prevPos{0.0f}, velocity{0.0f}, angularVelocity{0.0f};
		glm::quat prevRot{1.0f, 0.0f, 0.0f, 0.0f};
	};

	struct InspectionGunRig {
		std::shared_ptr<fe::Object> gun;
		fe::Object* slide = nullptr;
		glm::vec3 slideRest{0.0f};
		float slideTravel = 0.0f, slideTimer = 0.0f;
	};

	struct RangeLane { float z = 0.0f, targetY = 0.0f, railY = 0.0f; };

	struct RangeCarriage {
		std::shared_ptr<fe::Object> rod, hanger;
		size_t id = 0, lane = 0;
		float x = 0.0f, railY = 0.0f, targetY = 0.0f, z = 0.0f, direction = 1.0f, exitX = 0.0f;
		bool active = true;
	};

	struct ArrowShot : FadeState {
		std::shared_ptr<fe::Object> object;
		glm::vec3 prevPos{0.0f}, velocity{0.0f}, attachmentLocalPos{0.0f};
		glm::quat prevOrientation{1.0f, 0.0f, 0.0f, 0.0f}, attachmentLocalOrientation{1.0f, 0.0f, 0.0f, 0.0f};
		float life = 0.0f;
		bool stuck = false;
		size_t targetId = 0;
	};

	struct TargetState : FadeState {
		std::shared_ptr<fe::Object> object;
		size_t id = 0;
		std::array<TargetZoneInfo, 3> zones{};
		glm::vec3 prevPos{0.0f}, velocity{0.0f}, angularVelocity{0.0f};
		glm::quat prevOrientation{1.0f, 0.0f, 0.0f, 0.0f};
		bool attachedToRod = true;
	};

public:
	explicit SuperFlight(fe::XRGameOptions options) : fe::EditableGame(options) {
		SetClearColor(0.05f, 0.07f, 0.12f);
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
		LoadShaders("resources/shaders/VertexShader_gles300.glsl", "resources/shaders/FragmentShader_gles300.glsl");
#else
		if (!options.useVulkan)
			LoadShaders("resources/shaders/VertexShader_gl330.glsl", "resources/shaders/FragmentShader_gl330.glsl");
#endif
#ifdef FE_HAS_VULKAN
		if (options.useVulkan) {
			LoadShaders<fe::VertexArray>("resources/shaders/VertexShader_vk_array.spv", "resources/shaders/FragmentShader_vk_array.spv");
			LoadShaders<VoxelPackedVertex>("resources/shaders/VertexShader_vk_foxcraft.spv", "resources/shaders/FragmentShader_vk_array.spv");
			chunkBatcher_ = std::make_unique<ChunkBatcher>(static_cast<fe::VulkanDevice*>(renderDevice.get()), ChunkMesher::BuildBlockTextureImages());
			chunkManager->SetBatcher(chunkBatcher_.get());
			chunkManager->SetUseBatcherPath(true);
		}
#endif
		playerHeight = 1.2f;
		camera->SetPos(glm::vec3(0.0f, 70.0f, 0.0f));
		camera->LookAt(glm::vec3(0.0f, 70.0f, -10.0f));
	}

	~SuperFlight() override {
		if (!useVulkan && !windows.empty()) getWindow<fe::SDLWindow>()->MakeCurrentGLContext();
		ReleaseShockwaveTarget();
		if (shockwaveVao_) glDeleteVertexArrays(1, &shockwaveVao_);
	}

	void triggerShockwave(const glm::vec3& worldPos) {
		(void)worldPos;
		return; // shockwave disabled
		const double now = fpsCounter.getTime();
		if (shockwaveCount_ == maxShockwaves_) {
			for (size_t i = 0; i + 1 < maxShockwaves_; ++i) shockwaves_[i] = shockwaves_[i + 1];
		} else {
			++shockwaveCount_;
		}
		shockwaves_[shockwaveCount_ - 1] = Shockwave{worldPos, now};
	}

	void Init() override {
		auto* window = getWindow<fe::SDLWindow>();
		window->Show();
		window->DisableVSync();
		camera->SetAspect(window->width, window->height);
		SetupWorld();
		InitSoundEffects();
		LoadHandModel();
		// Touch generates synthetic mouse events by default; handle finger events directly
		// so a tap/drag on mobile only drives one charge gesture.
		SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
		window->StartMouseCapture();
	}

	void Step() override {
		ProcessInput();
		const float dt = static_cast<float>(fpsCounter.deltaTime);
		auto* window = getWindow<fe::SDLWindow>();
		WalkingUpdate(window);
		const bool hDown = window->IsKeyDown(SDL_SCANCODE_H);
		if (hDown && !desertTestKeyWasDown_) TriggerInspectionGunSlide(1);
		desertTestKeyWasDown_ = hDown;
		Update();
		TickGame(dt);
		SyncCameraToPlayer();
		Redraw();
	}

	void UpdateXR(float dt) override { TickGame(dt); }

	void TickGame(float dt) {
		if (GetOpenXR().IsSessionRunning()) UpdateControllerCubes(dt);
		else UpdateScreenBow(dt);
		UpdateInspectionGunSlides(dt);
		UpdateProjectilesAndTargets(dt);
		RespawnIfFell();
		ApplyVREyeHeight();
		UpdateTunnel(dt);
		localClouds_.Update(dt);
	}

	void SetupWorld() {
		if (auto* physics = GetPhysicsFactory()) physics->SetGravity(glm::vec3(0.0f, -20.0f, 0.0f));
		CreatePlayer();
		CreateControllerCubes();
		CreateShootingRange();
		if (tunnelEnabled_) CreateTunnel();
		CreateBow();
		CreateGunInspection();
		CreateSky();
		CreateLocalClouds();
	}

	glm::vec3 TunnelCenter() const { return player ? player->state.position + glm::vec3(0.0f, 1.0f, 0.0f) : camera->GetPos(); }
	static glm::quat TunnelOrientation() { return glm::angleAxis(glm::radians(180.0f), glm::vec3(0.0f, 1.0f, 0.0f)); }

	void CreateTunnel() {
		if (!scene || (tunnel_ && tunnel_->IsSpawned())) return;
		tunnel_ = std::make_unique<fe::TunnelGenerator>();
		auto& settings = tunnel_->GetSettings();
		settings.radius = tunnelRadius_;
		settings.activeSegments = tunnelSegments_;
		settings.maxSegments = 16;
		settings.flowSpeed = tunnelFlowSpeed_;
		settings.followSpeed = 0.0f;
		settings.segmentLength = 18.0f;
		settings.tunnelSegments = 48;
		settings.subdivisionsPerSegment = 24;
		settings.insideOut = true;
		settings.color = glm::vec3(0.55f, 0.08f, 0.12f);
		const glm::vec3 center = TunnelCenter();
		tunnel_->Spawn(*scene, center);
		tunnel_->Update(center, TunnelOrientation(), 0.0f);
	}

	void RebuildTunnel() {
		if (tunnel_) tunnel_->Despawn();
		tunnel_.reset();
		if (tunnelEnabled_) CreateTunnel();
	}

	void UpdateTunnel(float dt) {
		if (!tunnelEnabled_) {
			if (tunnel_ && tunnel_->IsSpawned()) tunnel_->Despawn();
			return;
		}
		if (!tunnel_ || !tunnel_->IsSpawned()) {
			CreateTunnel();
			if (!tunnel_) return;
		}
		tunnel_->Update(TunnelCenter(), TunnelOrientation(), dt);
	}

	void LoadHandModel() {
		constexpr const char* handPath = "resources/Hand.glb";
		handModels_[1] = std::make_unique<HandModel>(handPath);
		if (!handModels_[1]->IsLoaded()) {
			fe::LogToFile(std::string("Failed to load hand model: ") + handPath);
			handModels_[1].reset();
			return;
		}
		scene->AddObject(handModels_[1]->GetRoot());
		fe::LogToFile(std::string("Loaded right hand model: ") + handModels_[1]->GetAnimationName()
			+ ", armature: " + handModels_[1]->GetArmatureName() + ", bones: " + std::to_string(handModels_[1]->GetBoneNames().size()));
		handModels_[1]->SetPlacement(handPosition_, handScale_);
	}

	static void TintFirstMesh(fe::Object& object, glm::vec3 color) {
		object.color = color;
		if (!object.meshes.empty()) object.meshes[0]->SetColor(glm::vec4(color, 1.0f));
	}

	static fe::Object* AddChildMesh(fe::Object& parent, std::unique_ptr<fe::Object> child) {
		fe::Object* raw = child.get();
		parent.AddChild(std::move(child));
		return raw;
	}

	fe::Object* AddChildCube(fe::Object& parent, const char* name, glm::vec3 color) {
		auto child = std::make_unique<fe::Object>(fe::Primitives::GenerateCube(1.0f));
		child->name = name;
		child->isStatic = true;
		TintFirstMesh(*child, color);
		return AddChildMesh(parent, std::move(child));
	}

	std::shared_ptr<fe::Object> AddCube(const char* name, glm::vec3 color, float size, glm::vec3 position) {
		auto object = std::make_shared<fe::Object>(fe::Primitives::GenerateCube(size));
		object->name = name;
		object->color = color;
		object->SetPosition(position);
		object->isStatic = true;
		scene->AddObject(object);
		return object;
	}

	std::shared_ptr<fe::Object> AddMeshObject(const char* name, fe::Mesh<> mesh, glm::vec3 color, glm::vec3 position) {
		auto object = std::make_shared<fe::Object>(std::move(mesh));
		object->name = name;
		object->isStatic = true;
		TintFirstMesh(*object, color);
		object->SetPosition(position);
		scene->AddObject(object);
		return object;
	}

	std::shared_ptr<fe::Object> AddRangeBlock(const char* name, glm::vec3 color, glm::vec3 size, glm::vec3 position) {
		auto object = AddCube(name, color, 1.0f, position);
		object->SetScale(size);
		return object;
	}

	static void SetSegment(fe::Object* object, const glm::vec3& a, const glm::vec3& b, float thickness) {
		if (!object) return;
		const glm::vec3 direction = b - a;
		const float length = glm::length(direction);
		if (length < 1e-6f) { object->visible = false; return; }
		object->visible = true;
		object->SetPosition((a + b) * 0.5f);
		object->SetOrientation(RotationFromTo(glm::vec3(0.0f, 0.0f, 1.0f), direction / length));
		object->SetScale(glm::vec3(thickness, thickness, length));
	}

	std::shared_ptr<fe::Object> AddRangeSegment(const char* name, glm::vec3 color, const glm::vec3& a, const glm::vec3& b, float thickness) {
		auto object = AddCube(name, color, 1.0f, (a + b) * 0.5f);
		SetSegment(object.get(), a, b, thickness);
		return object;
	}

	void CreateControllerCubes() {
		const auto input = GetWorldInputState();
		const char* names[2] = {"LeftController", "RightController"};
		const glm::vec3 colors[2] = {{0.2f, 0.8f, 1.0f}, {1.0f, 0.5f, 0.1f}};
		const glm::vec3 offsets[2] = {{-0.25f, 1.2f, -0.3f}, {0.25f, 1.2f, -0.3f}};
		const bool active[2] = {input.leftGripPoseActive, input.rightGripPoseActive};
		for (size_t i = 0; i < 2; ++i) {
			hands_[i].cube = AddCube(names[i], colors[i], 0.08f, playerSpawn + offsets[i]);
			hands_[i].cube->visible = (i == 1) && active[i];
		}
	}

	static void PushTri(std::vector<unsigned int>& indices, unsigned int a, unsigned int b, unsigned int c) {
		indices.insert(indices.end(), {a, b, c});
	}

	static void PushQuad(std::vector<unsigned int>& indices, unsigned int a, unsigned int b, unsigned int c, unsigned int d) {
		PushTri(indices, a, b, c);
		PushTri(indices, a, c, d);
	}

	static void AppendTransformedMesh(std::vector<fe::Vertex>& vertices, std::vector<unsigned int>& indices, const fe::Mesh<>& source,
		const glm::vec3& translation, const glm::quat& rotation, const glm::vec3& scale) {
		const unsigned int offset = static_cast<unsigned int>(vertices.size());
		auto inv = [](float s) { return std::abs(s) > 1e-6f ? 1.0f / s : 1.0f; };
		const glm::vec3 inverseScale(inv(scale.x), inv(scale.y), inv(scale.z));
		for (auto vertex : source.vertices) {
			vertex.position = translation + rotation * glm::vec3(vertex.position.x * scale.x, vertex.position.y * scale.y, vertex.position.z * scale.z);
			vertex.normal = glm::normalize(rotation * glm::vec3(vertex.normal.x * inverseScale.x, vertex.normal.y * inverseScale.y, vertex.normal.z * inverseScale.z));
			vertices.push_back(vertex);
		}
		for (unsigned int index : source.indices) indices.push_back(index + offset);
	}

	static void AppendBox(std::vector<fe::Vertex>& vertices, std::vector<unsigned int>& indices,
		const glm::vec3& pos, const glm::vec3& scale, const glm::quat& rot = glm::quat(1.0f, 0.0f, 0.0f, 0.0f)) {
		static const fe::Mesh<> unitCube = fe::Primitives::GenerateCube(1.0f);
		AppendTransformedMesh(vertices, indices, unitCube, pos, rot, scale);
	}

	static fe::Mesh<> MakeConeMesh(float radius, float height, int sides = 8) {
		constexpr float pi = 3.14159265359f;
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		auto addRing = [&](float nz, bool radial) {
			const unsigned int base = static_cast<unsigned int>(vertices.size());
			for (int i = 0; i < sides; ++i) {
				const float angle = 2.0f * pi * i / sides, c = std::cos(angle), s = std::sin(angle);
				const glm::vec3 normal = radial ? glm::normalize(glm::vec3(c, s, nz)) : glm::vec3(0.0f, 0.0f, nz);
				vertices.emplace_back(radius * c, radius * s, 0.0f, normal.x, normal.y, normal.z, static_cast<float>(i) / sides, 0.0f);
			}
			return base;
		};
		const unsigned int baseRing0 = addRing(0.35f, true);
		const unsigned int tip = static_cast<unsigned int>(vertices.size());
		vertices.emplace_back(0.0f, 0.0f, height, 0.0f, 0.0f, 1.0f, 0.5f, 1.0f);
		const unsigned int baseCenter = static_cast<unsigned int>(vertices.size());
		vertices.emplace_back(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.5f, 0.5f);
		const unsigned int baseRing = addRing(-1.0f, false);
		for (int i = 0; i < sides; ++i) {
			const unsigned int next = (i + 1) % sides, cur = static_cast<unsigned int>(i);
			PushTri(indices, baseRing0 + cur, baseRing0 + next, tip);
			PushTri(indices, baseCenter, baseRing + next, baseRing + cur);
		}
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	std::shared_ptr<fe::Object> MakeArrowObject(const char* name, const glm::vec3& position) {
		const float tailZ = -arrowLength_ * 0.50f, headLength = std::min(0.10f, arrowLength_ * 0.2f), shaftLength = arrowLength_ - headLength;
		std::vector<fe::Vertex> shaftVertices, tipVertices, fletchingVertices;
		std::vector<unsigned int> shaftIndices, tipIndices, fletchingIndices;

		AppendBox(shaftVertices, shaftIndices, {0.0f, 0.0f, tailZ + shaftLength * 0.5f}, {arrowRadius_ * 2.0f, arrowRadius_ * 2.0f, shaftLength});
		AppendTransformedMesh(tipVertices, tipIndices, MakeConeMesh(arrowRadius_ * 1.5f, headLength), {0.0f, 0.0f, tailZ + shaftLength}, glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));

		const float finLength = arrowLength_ * 0.12f, finZ = tailZ + finLength * 0.8f;
		AppendBox(fletchingVertices, fletchingIndices, {0.0f, 0.0f, finZ}, {0.003f, arrowRadius_ * 4.2f, finLength});
		AppendBox(fletchingVertices, fletchingIndices, {0.0f, 0.0f, finZ}, {0.003f, arrowRadius_ * 4.2f, finLength}, glm::angleAxis(glm::radians(90.0f), glm::vec3(0.0f, 0.0f, 1.0f)));

		auto object = std::make_shared<fe::Object>(fe::Mesh<>(std::move(shaftVertices), std::move(shaftIndices)));
		object->name = name;
		object->isStatic = true;
		TintFirstMesh(*object, {0.90f, 0.88f, 0.72f});

		// The renderer takes RGB from each Object, so use child objects for independent part colors.
		auto tip = std::make_unique<fe::Object>(fe::Mesh<>(std::move(tipVertices), std::move(tipIndices)));
		tip->name = "ArrowTip";
		tip->isStatic = true;
		TintFirstMesh(*tip, {0.15f, 0.15f, 0.15f});
		object->AddChild(std::move(tip));

		auto fletchings = std::make_unique<fe::Object>(fe::Mesh<>(std::move(fletchingVertices), std::move(fletchingIndices)));
		fletchings->name = "ArrowFletchings";
		fletchings->isStatic = true;
		TintFirstMesh(*fletchings, {1.0f, 1.0f, 1.0f});
		object->AddChild(std::move(fletchings));

		object->SetPosition(position);
		scene->AddObject(object);
		return object;
	}

	static fe::ImageData MakeSolidColorImage(const glm::vec3& color) {
		fe::ImageData image;
		image.width = 1;
		image.height = 1;
		image.channels = 4;
		auto toByte = [](float value) { return static_cast<unsigned char>(std::lround(glm::clamp(value, 0.0f, 1.0f) * 255.0f)); };
		image.pixels = {toByte(color.r), toByte(color.g), toByte(color.b), 255};
		return image;
	}

	static glm::vec3 AverageImageColor(const fe::ImageData& image) {
		if (image.channels < 3 || image.pixels.empty()) return {0.42f, 0.25f, 0.12f};
		glm::vec3 sum{0.0f};
		size_t count = 0;
		for (size_t i = 0; i + 2 < image.pixels.size(); i += image.channels) {
			sum += glm::vec3(image.pixels[i], image.pixels[i + 1], image.pixels[i + 2]);
			++count;
		}
		return count > 0 ? sum / (static_cast<float>(count) * 255.0f) : glm::vec3(0.42f, 0.25f, 0.12f);
	}

	struct DaubTextureChoice {
		int index;
		int rotation;
	};

	static DaubTextureChoice ChooseDaubTexture(int previous = -1) {
		constexpr int count = 3;
		const float roll = fe::Random::NextFloat();
		int index = roll < 1.0f / count ? 0 : roll < 2.0f / count ? 1 : 2;
		// Avoid an immediate repeat while retaining a probabilistic choice.
		if (index == previous) {
			const int offset = fe::Random::NextInt(1, count - 1);
			index = (previous + offset) % count;
		}
		return {index, fe::Random::NextInt(1, 3)};
	}

	static void RotateTextureUVs(fe::Mesh<>& mesh, int rotation, float scaleU, float scaleV) {
		for (auto& vertex : mesh.vertices) {
			const float u = vertex.uv.x, v = vertex.uv.y;
			float rotatedU = u, rotatedV = v;
			switch (rotation % 4) {
				case 1: rotatedU = v; rotatedV = 1.0f - u; break;
				case 2: rotatedU = 1.0f - u; rotatedV = 1.0f - v; break;
				case 3: rotatedU = 1.0f - v; rotatedV = u; break;
				default: break;
			}
			vertex.uv = {rotatedU * scaleU, rotatedV * scaleV};
		}
	}

	fe::Mesh<> MakeTargetRegionMesh(float innerRadius, float outerRadius, bool includeSideWalls) const {
		constexpr int sides = 32;
		constexpr float pi = 3.14159265359f;
		const float halfThickness = targetThickness_ * 0.5f;
		innerRadius = glm::clamp(innerRadius, 0.0f, outerRadius);
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		auto addCapRing = [&](float radius, float z, float normalZ) {
			const unsigned int start = static_cast<unsigned int>(vertices.size());
			for (int i = 0; i < sides; ++i) {
				const float angle = 2.0f * pi * i / sides, x = radius * std::cos(angle), y = radius * std::sin(angle);
				vertices.emplace_back(x, y, z, 0.0f, 0.0f, normalZ, 0.5f + 0.5f * x / targetRadius_, 0.5f + 0.5f * y / targetRadius_);
			}
			return start;
		};
		auto addSideRing = [&](float radius, float z) {
			const unsigned int start = static_cast<unsigned int>(vertices.size());
			for (int i = 0; i < sides; ++i) {
				const float angle = 2.0f * pi * i / sides, c = std::cos(angle), s = std::sin(angle);
				vertices.emplace_back(radius * c, radius * s, z, c, s, 0.0f, static_cast<float>(i) / sides, z > 0.0f ? 1.0f : 0.0f);
			}
			return start;
		};
		auto addRim = [&](unsigned int back, unsigned int front) {
			if (!includeSideWalls) return;
			for (int i = 0; i < sides; ++i) {
				const unsigned int next = (i + 1) % sides, cur = static_cast<unsigned int>(i);
				PushQuad(indices, back + cur, back + next, front + next, front + cur);
			}
		};

		if (innerRadius <= 1e-6f) {
			const unsigned int frontCap = addCapRing(outerRadius, halfThickness, 1.0f), backCap = addCapRing(outerRadius, -halfThickness, -1.0f);
			const unsigned int frontCenter = static_cast<unsigned int>(vertices.size());
			vertices.emplace_back(0.0f, 0.0f, halfThickness, 0.0f, 0.0f, 1.0f, 0.5f, 0.5f);
			const unsigned int backCenter = static_cast<unsigned int>(vertices.size());
			vertices.emplace_back(0.0f, 0.0f, -halfThickness, 0.0f, 0.0f, -1.0f, 0.5f, 0.5f);
			unsigned int backSide = 0, frontSide = 0;
			if (includeSideWalls) { backSide = addSideRing(outerRadius, -halfThickness); frontSide = addSideRing(outerRadius, halfThickness); }
			for (int i = 0; i < sides; ++i) {
				const unsigned int next = (i + 1) % sides, cur = static_cast<unsigned int>(i);
				PushTri(indices, frontCenter, frontCap + cur, frontCap + next);
				PushTri(indices, backCenter, backCap + next, backCap + cur);
			}
			addRim(backSide, frontSide);
			return fe::Mesh<>(std::move(vertices), std::move(indices));
		}

		const unsigned int frontOuter = addCapRing(outerRadius, halfThickness, 1.0f), frontInner = addCapRing(innerRadius, halfThickness, 1.0f);
		const unsigned int backOuter = addCapRing(outerRadius, -halfThickness, -1.0f), backInner = addCapRing(innerRadius, -halfThickness, -1.0f);
		unsigned int backSide = 0, frontSide = 0;
		if (includeSideWalls) { backSide = addSideRing(outerRadius, -halfThickness); frontSide = addSideRing(outerRadius, halfThickness); }
		for (int i = 0; i < sides; ++i) {
			const unsigned int next = (i + 1) % sides, cur = static_cast<unsigned int>(i);
			PushTri(indices, frontOuter + cur, frontOuter + next, frontInner + next);
			PushTri(indices, frontOuter + cur, frontInner + next, frontInner + cur);
			PushTri(indices, backOuter + cur, backInner + next, backOuter + next);
			PushTri(indices, backOuter + cur, backInner + cur, backInner + next);
		}
		addRim(backSide, frontSide);
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	void CreateBow() {
		bowRod_ = std::make_shared<fe::Object>();
		bowRod_->name = "Bow";
		bowRod_->isStatic = true;
		bowRod_->visible = false;
		scene->AddObject(bowRod_);
		bowGrip_ = AddChildCube(*bowRod_, "BowGrip", {0.45f, 0.05f, 0.12f});
		for (auto& part : bowLimbParts_) part = AddChildCube(*bowRod_, "BowLimb", {0.45f, 0.28f, 0.14f});
		for (auto& part : bowStringParts_) part = AddChildCube(*bowRod_, "BowString", {0.82f, 0.78f, 0.62f});
		bowArrow_ = MakeArrowObject("BowArrow", playerSpawn + glm::vec3(-0.25f, 1.2f, -0.3f));
		bowArrow_->visible = false;
	}

	static fe::Mesh<> MakeInspectionCylinder(float radius, float length, int sides = 12) {
		constexpr float pi = 3.14159265359f;
		sides = std::max(3, sides);
		const float halfLength = length * 0.5f;
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		auto addRing = [&](float z, float nz, float radial, float v) {
			const unsigned int base = static_cast<unsigned int>(vertices.size());
			for (int i = 0; i < sides; ++i) {
				const float angle = 2.0f * pi * i / sides, c = std::cos(angle), s = std::sin(angle);
				vertices.emplace_back(radius * c, radius * s, z, radial * c, radial * s, nz, static_cast<float>(i) / sides, v);
			}
			return base;
		};
		addRing(-halfLength, 0.0f, 1.0f, 0.0f);
		addRing(halfLength, 0.0f, 1.0f, 1.0f);
		const unsigned int lowerCenter = static_cast<unsigned int>(vertices.size());
		vertices.emplace_back(0.0f, 0.0f, -halfLength, 0.0f, 0.0f, -1.0f, 0.5f, 0.5f);
		const unsigned int lowerCap = addRing(-halfLength, -1.0f, 0.0f, 0.0f);
		const unsigned int upperCenter = static_cast<unsigned int>(vertices.size());
		vertices.emplace_back(0.0f, 0.0f, halfLength, 0.0f, 0.0f, 1.0f, 0.5f, 0.5f);
		const unsigned int upperCap = addRing(halfLength, 1.0f, 0.0f, 1.0f);
		for (int i = 0; i < sides; ++i) {
			const unsigned int cur = static_cast<unsigned int>(i), next = static_cast<unsigned int>((i + 1) % sides);
			PushQuad(indices, cur, next, sides + next, sides + cur);
			PushTri(indices, lowerCenter, lowerCap + next, lowerCap + cur);
			PushTri(indices, upperCenter, upperCap + cur, upperCap + next);
		}
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	static fe::Mesh<> MakeInspectionBulletMesh() {
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		constexpr float radius = 0.018f, bodyLength = 0.07f;
		AppendTransformedMesh(vertices, indices, MakeInspectionCylinder(radius, bodyLength), glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));
		AppendTransformedMesh(vertices, indices, MakeConeMesh(radius, 0.035f), {0.0f, 0.0f, bodyLength * 0.5f}, glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	static fe::Mesh<> MakeInspectionGunSlideMesh(float width, float height, float length, bool desertEagle) {
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		AppendBox(vertices, indices, glm::vec3(0.0f), {width, height, length});
		AppendBox(vertices, indices, {0.0f, height * 0.5f + 0.012f, length * 0.32f}, {width * 0.25f, 0.025f, 0.035f});
		AppendBox(vertices, indices, {0.0f, height * 0.5f + 0.012f, -length * 0.35f}, {width * 0.25f, 0.025f, 0.035f});
		const int serrationCount = desertEagle ? 5 : 3;
		for (int i = 0; i < serrationCount; ++i)
			AppendBox(vertices, indices, {0.0f, 0.0f, -length * 0.38f + static_cast<float>(i) * 0.018f}, {width * 1.02f, height * 0.65f, 0.008f});
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	static fe::Mesh<> MakeInspectionMagazineMesh(bool desertEagle) {
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		auto addBox = [&](glm::vec3 position, glm::vec3 scale) { AppendBox(vertices, indices, position, scale); };
		if (desertEagle) {
			addBox({0.0f, 0.065f, 0.0f}, {0.10f, 0.17f, 0.055f});
			addBox({0.0f, -0.065f, -0.02f}, {0.10f, 0.16f, 0.055f});
			addBox({0.0f, -0.18f, -0.05f}, {0.10f, 0.14f, 0.055f});
			addBox({0.0f, -0.255f, -0.06f}, {0.13f, 0.03f, 0.07f});
			addBox({0.0f, 0.155f, 0.0f}, {0.11f, 0.02f, 0.06f});
		} else {
			addBox({0.0f, 0.0f, 0.0f}, {0.085f, 0.24f, 0.045f});
			addBox({0.0f, -0.125f, -0.008f}, {0.11f, 0.03f, 0.06f});
			addBox({0.0f, 0.125f, 0.0f}, {0.09f, 0.02f, 0.05f});
		}
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	std::shared_ptr<fe::Object> CreateInspectionMagazine(const char* name, const glm::vec3& position, const glm::quat& orientation, bool desertEagle) {
		if (!scene) return nullptr;
		auto magazine = std::make_shared<fe::Object>(MakeInspectionMagazineMesh(desertEagle));
		magazine->name = name;
		magazine->isStatic = true;
		TintFirstMesh(*magazine, desertEagle ? glm::vec3(0.25f, 0.27f, 0.30f) : glm::vec3(0.08f, 0.09f, 0.10f));
		magazine->SetPosition(position);
		magazine->SetOrientation(orientation);
		scene->AddObject(magazine);
		return magazine;
	}

	std::shared_ptr<fe::Object> CreateInspectionGun(const char* name, const glm::vec3& position, const glm::quat& orientation, bool desertEagle, size_t index) {
		if (!scene || index >= inspectionGuns_.size()) return nullptr;
		auto gun = std::make_shared<fe::Object>();
		gun->name = name;
		gun->isStatic = true;
		gun->SetPosition(position);
		gun->SetOrientation(orientation);
		scene->AddObject(gun);
		auto& rig = inspectionGuns_[index];
		rig.gun = gun;

		const float slideLength = desertEagle ? 0.62f : 0.36f, slideWidth = desertEagle ? 0.13f : 0.10f, slideHeight = desertEagle ? 0.105f : 0.075f;
		const glm::vec3 slideRest(0.0f, 0.055f, desertEagle ? 0.09f : 0.02f);
		const glm::vec3 slideColor = desertEagle ? glm::vec3(0.42f, 0.44f, 0.47f) : glm::vec3(0.12f, 0.14f, 0.16f);
		auto slide = std::make_unique<fe::Object>(MakeInspectionGunSlideMesh(slideWidth, slideHeight, slideLength, desertEagle));
		slide->name = "Slide";
		slide->isStatic = true;
		TintFirstMesh(*slide, slideColor);
		rig.slide = AddChildMesh(*gun, std::move(slide));
		rig.slide->SetPosition(slideRest);
		rig.slideRest = slideRest;
		rig.slideTravel = desertEagle ? 0.075f : 0.055f;
		rig.slideTimer = 0.0f;

		struct PartSpec { const char* name; glm::vec3 color, pos, scale; bool tilt; };
		const glm::vec3 slideDark{0.05f, 0.05f, 0.06f};
		const float barrelLength = desertEagle ? 0.20f : 0.16f, barrelZ = desertEagle ? 0.29f : 0.23f, barrelRadius = desertEagle ? 0.065f : 0.045f;
		const PartSpec parts[] = {
			{"Frame", desertEagle ? glm::vec3(0.10f, 0.11f, 0.13f) : glm::vec3(0.07f, 0.08f, 0.09f),
				{0.0f, desertEagle ? -0.035f : -0.025f, 0.09f}, {desertEagle ? 0.12f : 0.09f, desertEagle ? 0.09f : 0.075f, desertEagle ? 0.58f : 0.30f}, false},
			{"Barrel", {0.06f, 0.07f, 0.08f}, {0.0f, slideRest.y, barrelZ}, {barrelRadius, barrelRadius, barrelLength}, false},
			{"Muzzle", {0.03f, 0.03f, 0.035f}, {0.0f, slideRest.y, barrelZ + barrelLength * 0.5f + 0.012f}, {barrelRadius * 1.2f, barrelRadius * 1.2f, 0.025f}, false},
			{"Grip", desertEagle ? glm::vec3(0.12f, 0.10f, 0.08f) : glm::vec3(0.06f, 0.07f, 0.08f),
				{0.0f, -0.18f, desertEagle ? -0.175f : -0.13f}, {desertEagle ? 0.11f : 0.09f, desertEagle ? 0.29f : 0.25f, desertEagle ? 0.13f : 0.11f}, true},
			{"GunMagazine", {0.06f, 0.06f, 0.07f}, {0.0f, desertEagle ? -0.22f : -0.19f, desertEagle ? -0.14f : -0.12f},
				{desertEagle ? 0.095f : 0.075f, desertEagle ? 0.24f : 0.20f, desertEagle ? 0.09f : 0.075f}, true},
			{"TriggerGuardBottom", slideDark, {0.0f, desertEagle ? -0.13f : -0.105f, 0.02f}, {desertEagle ? 0.045f : 0.035f, 0.025f, desertEagle ? 0.20f : 0.16f}, false},
			{"TriggerGuardFront", slideDark, {0.0f, desertEagle ? -0.07f : -0.055f, desertEagle ? 0.12f : 0.09f}, {desertEagle ? 0.045f : 0.035f, desertEagle ? 0.12f : 0.10f, 0.025f}, false},
			{"Trigger", {0.04f, 0.04f, 0.05f}, {0.0f, -0.075f, 0.025f}, {0.025f, 0.06f, 0.025f}, false}
		};
		const glm::quat gripRot = glm::angleAxis(glm::radians(desertEagle ? 20.0f : 15.0f), glm::vec3(1.0f, 0.0f, 0.0f));
		for (const auto& spec : parts) {
			auto* part = AddChildCube(*gun, spec.name, spec.color);
			part->SetPosition(spec.pos);
			part->SetScale(spec.scale);
			if (spec.tilt) part->SetOrientation(gripRot);
		}
		return gun;
	}

	void TriggerInspectionGunSlide(size_t index) {
		if (index >= inspectionGuns_.size()) return;
		inspectionGuns_[index].slideTimer = inspectionSlideDuration_;
	}

	void UpdateInspectionGunSlides(float dt) {
		dt = std::max(0.0f, dt);
		for (auto& rig : inspectionGuns_) {
			if (!rig.slide) continue;
			rig.slideTimer = std::max(0.0f, rig.slideTimer - dt);
			const float t = inspectionSlideDuration_ > 0.0f ? std::clamp((inspectionSlideDuration_ - rig.slideTimer) / inspectionSlideDuration_, 0.0f, 1.0f) : 1.0f;
			const float extension = t < 0.35f ? t / 0.35f : (1.0f - t) / 0.65f;
			rig.slide->SetPosition(rig.slideRest + glm::vec3(0.0f, 0.0f, -rig.slideTravel * std::clamp(extension, 0.0f, 1.0f)));
		}
	}

	void CreateGunInspection() {
		if (!scene) return;
		const glm::vec3 origin = playerSpawn + glm::vec3(-2.0f, 1.0f, -2.0f);
		const glm::quat inspectionRotation = glm::angleAxis(glm::radians(90.0f), glm::vec3(0.0f, 1.0f, 0.0f));
		CreateInspectionGun("InspectionDesertEagle", origin + glm::vec3(0.0f, -0.20f, 0.0f), inspectionRotation, true, 1);
		for (int i = 0; i < 3; ++i) {
			const float x = -0.45f + 0.22f * static_cast<float>(i);
			auto casing = AddMeshObject(("InspectionCasing" + std::to_string(i)).c_str(), MakeInspectionCylinder(0.022f, 0.075f), {0.72f, 0.48f, 0.16f}, origin + glm::vec3(x, -0.65f, 0.45f));
			casing->SetOrientation(inspectionRotation);
			auto bullet = AddMeshObject(("InspectionBullet" + std::to_string(i)).c_str(), MakeInspectionBulletMesh(), {0.55f, 0.58f, 0.62f}, origin + glm::vec3(x, -0.65f, 0.75f));
			bullet->SetOrientation(inspectionRotation);
		}
		CreateInspectionMagazine("InspectionMagazine", origin + glm::vec3(0.45f, 0.05f, 0.45f), inspectionRotation, false);
	}

	void CreateRangeBox(const std::string& name, const glm::vec3& center, int outwardSign) {
		const glm::vec3 wood{0.42f, 0.25f, 0.12f}, darkWood{0.25f, 0.14f, 0.07f};
		constexpr float halfX = rangeBoxHalfWidth_, halfY = 0.55f, halfZ = 0.42f;
		AddRangeBlock((name + "Bottom").c_str(), darkWood, {halfX * 2.0f, 0.12f, halfZ * 2.0f}, center + glm::vec3(0.0f, -halfY, 0.0f));
		AddRangeBlock((name + "Back").c_str(), wood, {0.12f, halfY * 2.0f, halfZ * 2.0f}, center + glm::vec3(outwardSign * halfX, 0.0f, 0.0f));
		AddRangeBlock((name + "SideA").c_str(), wood, {halfX * 2.0f, halfY * 2.0f, 0.12f}, center + glm::vec3(0.0f, 0.0f, -halfZ));
		AddRangeBlock((name + "SideB").c_str(), wood, {halfX * 2.0f, halfY * 2.0f, 0.12f}, center + glm::vec3(0.0f, 0.0f, halfZ));
		const float supportHeight = (center.y - halfY) - rangeGroundY_;
		if (supportHeight > 0.01f)
			AddRangeBlock((name + "Support").c_str(), darkWood, {0.20f, supportHeight, 0.20f}, {center.x, rangeGroundY_ + supportHeight * 0.5f, center.z});
		AddRangeSegment((name + "RailSupport").c_str(), darkWood,
			{center.x + outwardSign * halfX, rangeGroundY_, center.z}, {center.x + outwardSign * halfX, center.y + 0.85f, center.z}, 0.09f);
	}

	static bool FloorImageHasAlpha(const fe::ImageData& image) {
		if (image.channels != 4) return false;
		for (size_t i = 3; i < image.pixels.size(); i += 4) if (image.pixels[i] < 255) return true;
		return false;
	}

	static fe::ImageData CropFloorTextureTile(const fe::ImageData& sheet, int col, int rowFromTop, int xOffset = 0, int cropWidth = 16) {
		fe::ImageData out;
		constexpr int tileSize = 16;
		if (sheet.width < 3 * tileSize || sheet.height < 4 * tileSize || sheet.channels <= 0 || sheet.pixels.empty() ||
			col < 0 || col >= 3 || rowFromTop < 0 || rowFromTop >= 4 || xOffset < 0 || cropWidth <= 0 || xOffset + cropWidth > tileSize) return out;
		out.width = cropWidth;
		out.height = tileSize;
		out.channels = sheet.channels;
		const size_t rowBytes = static_cast<size_t>(cropWidth) * sheet.channels;
		out.pixels.resize(rowBytes * tileSize);
		const int srcX = col * tileSize + xOffset, srcY = sheet.height - (rowFromTop + 1) * tileSize;
		for (int y = 0; y < tileSize; ++y) {
			const auto src = sheet.pixels.begin() + (static_cast<size_t>(srcY + y) * sheet.width + srcX) * sheet.channels;
			std::copy(src, src + rowBytes, out.pixels.begin() + static_cast<size_t>(y) * rowBytes);
		}
		return out;
	}

	std::shared_ptr<fe::Object> AddFloorSection(const char* name, float xMin, float xMax, float zMin, float zMax,
		const char* topPath, const fe::ImageData* topImage, const char* sidePath, bool fitTopU, bool leftSide, bool rightSide,
		bool frontSide = true, bool backSide = true, bool flipTopU = false, bool flipTopV = false, bool rotateTop = false,
		float topUOffset = 0.0f, float topVOffset = 0.0f) {
		const float width = xMax - xMin, depth = zMax - zMin;
		if (!scene || width <= 0.0f || depth <= 0.0f) return nullptr;
		constexpr float thickness = 0.20f;
		const float topU = fitTopU ? 1.0f : width;
		fe::CubeUVs topUVs{};
		topUVs.top = {(flipTopU ? topU : 0.0f) + topUOffset, (flipTopV ? depth : 0.0f) + topVOffset,
			(flipTopU ? 0.0f : topU) + topUOffset, (flipTopV ? 0.0f : depth) + topVOffset};
		auto topMesh = fe::Primitives::GenerateCube({fe::PlaneDirection::Top}, topUVs);
		if (rotateTop) for (auto& vertex : topMesh.vertices) vertex.uv = {vertex.uv.y, vertex.uv.x};
		if (topImage && !topImage->pixels.empty()) {
			topMesh.loadTexture(*topImage, fe::TextureScaling::Nearest);
			if (FloorImageHasAlpha(*topImage)) topMesh.SetHasTransparency(true);
		} else {
			topMesh.loadTexture(topPath, fe::TextureScaling::Nearest);
		}

		auto object = std::make_shared<fe::Object>();
		object->name = name;
		object->isStatic = true;
		object->SetPosition({(xMin + xMax) * 0.5f, rangeGroundY_ - thickness * 0.5f, (zMin + zMax) * 0.5f});
		object->SetScale({width, thickness, depth});
		object->PushMesh(std::move(topMesh));

		std::vector<fe::PlaneDirection> fbDirs;
		if (frontSide) fbDirs.push_back(fe::PlaneDirection::Front);
		if (backSide) fbDirs.push_back(fe::PlaneDirection::Back);
		if (!fbDirs.empty()) {
			fe::CubeUVs uv{};
			uv.front = uv.back = {0.0f, 0.0f, fitTopU ? 1.0f : width, 1.0f};
			auto mesh = fe::Primitives::GenerateCube(fbDirs, uv);
			mesh.loadTexture(sidePath, fe::TextureScaling::Nearest);
			object->PushMesh(std::move(mesh));
		}
		for (const auto& side : {std::pair<bool, fe::PlaneDirection>{leftSide, fe::PlaneDirection::Left}, {rightSide, fe::PlaneDirection::Right}}) {
			if (!side.first) continue;
			fe::CubeUVs uv{};
			(side.second == fe::PlaneDirection::Left ? uv.left : uv.right) = {0.0f, 0.0f, depth, 1.0f};
			auto mesh = fe::Primitives::GenerateCube({side.second}, uv);
			mesh.loadTexture(sidePath, fe::TextureScaling::Nearest);
			object->PushMesh(std::move(mesh));
		}
		scene->AddObject(object);
		return object;
	}

	void CreateFloor() {
		const fe::ImageData grassSheet = fe::ImageLoader::Load("resources/textures/grass_top.png", 4);
		const fe::ImageData grassTop = CropFloorTextureTile(grassSheet, 1, 1);
		const fe::ImageData transitionTexture = fe::ImageLoader::Load("resources/textures/grass_side.png", 4);
		const fe::ImageData grassCorner = fe::ImageLoader::Load("resources/textures/grass_corner.png", 4);
		const float leftBoxCenter = rangeCenter_.x - rangeBoxCenterOffset_, rightBoxCenter = rangeCenter_.x + rangeBoxCenterOffset_;
		const float leftInnerEdge = leftBoxCenter + rangeBoxHalfWidth_, rightInnerEdge = rightBoxCenter - rangeBoxHalfWidth_;
		constexpr float textureSize = 1.0f, backwardExtension = 8.0f * textureSize, rearExtension = 3.0f * textureSize, sideExtension = 3.0f * textureSize;
		const float coreMinX = rangeCenter_.x - 10.0f, coreMaxX = rangeCenter_.x + 10.0f;
		const float coreMinZ = rangeCenter_.z - 4.0f * targetLaneSpacing_, coreMaxZ = playerSpawn.z + 2.0f;
		const float floorMinX = coreMinX - sideExtension, floorMaxX = coreMaxX + sideExtension;
		const float floorMinZ = coreMinZ - rearExtension, floorMaxZ = coreMaxZ + backwardExtension;
		floorMinX_ = floorMinX;
		floorMaxX_ = floorMaxX;
		floorMinZ_ = floorMinZ;
		floorMaxZ_ = floorMaxZ;
		const float rearTransitionMinZ = coreMinZ - textureSize;
		const float cobbleMinX = playerSpawn.x - 2.5f * textureSize, cobbleMaxX = cobbleMinX + 5.0f * textureSize;
		const float cobbleMinZ = playerSpawn.z - 1.5f * textureSize, cobbleMaxZ = cobbleMinZ + 5.0f * textureSize;

		AddFloorSection("FloorDirtBeforePatch", leftInnerEdge, rightInnerEdge, coreMinZ, cobbleMinZ, "resources/textures/dirt.png", nullptr, "resources/textures/dirt.png",
			false, false, false, false, false, false, false, false, 0.0f, 0.0f);
		AddFloorSection("FloorDirtAfterPatch", leftInnerEdge, rightInnerEdge, cobbleMaxZ, floorMaxZ, "resources/textures/dirt.png", nullptr, "resources/textures/dirt.png",
			false, false, false, true, false, false, false, false, 0.0f, cobbleMaxZ - coreMinZ);
		AddFloorSection("FloorDirtPatchLeft", leftInnerEdge, cobbleMinX, cobbleMinZ, cobbleMaxZ, "resources/textures/dirt.png", nullptr, "resources/textures/dirt.png",
			false, false, false, false, false, false, false, false, 0.0f, cobbleMinZ - coreMinZ);
		AddFloorSection("FloorDirtPatchRight", cobbleMaxX, rightInnerEdge, cobbleMinZ, cobbleMaxZ, "resources/textures/dirt.png", nullptr, "resources/textures/dirt.png",
			false, false, false, false, false, false, false, false, cobbleMaxX - leftInnerEdge, cobbleMinZ - coreMinZ);
		AddFloorSection("FloorCobblestonePatch", cobbleMinX, cobbleMaxX, cobbleMinZ, cobbleMaxZ, "resources/textures/cobblestone.png", nullptr, "resources/textures/cobblestone.png",
			false, false, false, false, false);
		AddFloorSection("FloorTransitionLeft", leftBoxCenter, leftInnerEdge, coreMinZ, floorMaxZ, "resources/textures/grass_side.png", &transitionTexture, "resources/textures/grass_side.png",
			true, false, false, true, false, true, false, true);
		AddFloorSection("FloorTransitionRight", rightInnerEdge, rightBoxCenter, coreMinZ, floorMaxZ, "resources/textures/grass_side.png", &transitionTexture, "resources/textures/grass_side.png",
			true, false, false, true, false, false, false, true);
		AddFloorSection("FloorGrassLeft", coreMinX, leftBoxCenter, coreMinZ, floorMaxZ, "resources/textures/grass.png", &grassTop, "resources/textures/grass_side.png",
			false, false, false, true, false);
		AddFloorSection("FloorGrassRight", rightBoxCenter, coreMaxX, coreMinZ, floorMaxZ, "resources/textures/grass.png", &grassTop, "resources/textures/grass_side.png",
			false, false, false, true, false);
		AddFloorSection("FloorRearEdgeGrassLeft", coreMinX, leftBoxCenter, rearTransitionMinZ, coreMinZ, "resources/textures/grass.png", &grassTop, "resources/textures/grass_side.png",
			false, false, false, false, false);
		AddFloorSection("FloorRearCornerLeft", leftBoxCenter, leftInnerEdge, rearTransitionMinZ, coreMinZ, "resources/textures/grass_corner.png", &grassCorner, "resources/textures/grass_side.png",
			true, false, false, false, false, true, true);
		AddFloorSection("FloorRearTransition", leftInnerEdge, rightInnerEdge, rearTransitionMinZ, coreMinZ, "resources/textures/grass_side.png", &transitionTexture, "resources/textures/grass_side.png",
			false, false, false, false, false, false, true);
		AddFloorSection("FloorRearCornerRight", rightInnerEdge, rightBoxCenter, rearTransitionMinZ, coreMinZ, "resources/textures/grass_corner.png", &grassCorner, "resources/textures/grass_side.png",
			true, false, false, false, false, false, true);
		AddFloorSection("FloorRearEdgeGrassRight", rightBoxCenter, coreMaxX, rearTransitionMinZ, coreMinZ, "resources/textures/grass.png", &grassTop, "resources/textures/grass_side.png",
			false, false, false, false, false);
		AddFloorSection("FloorRearGrass", coreMinX, coreMaxX, floorMinZ, rearTransitionMinZ, "resources/textures/grass.png", &grassTop, "resources/textures/grass_side.png",
			false, false, false, false, true);
		AddFloorSection("FloorSideGrassLeft", floorMinX, coreMinX, floorMinZ, floorMaxZ, "resources/textures/grass.png", &grassTop, "resources/textures/grass_side.png",
			false, true, false, true, true);
		AddFloorSection("FloorSideGrassRight", coreMaxX, floorMaxX, floorMinZ, floorMaxZ, "resources/textures/grass.png", &grassTop, "resources/textures/grass_side.png",
			false, false, true, true, true);

		if (auto* physics = GetPhysicsFactory()) {
			constexpr float floorThickness = 0.20f;
			const glm::vec3 floorSize(floorMaxX_ - floorMinX_, floorThickness, floorMaxZ_ - floorMinZ_);
			const glm::vec3 floorPosition((floorMinX_ + floorMaxX_) * 0.5f,
				rangeGroundY_ - floorThickness * 0.5f, (floorMinZ_ + floorMaxZ_) * 0.5f);
			if (auto body = physics->CreateObject(floorSize, false)) {
				body->SetPosition(floorPosition);
				auto floorCollider = std::make_shared<fe::Object>();
				floorCollider->name = "FloorCollision";
				floorCollider->isStatic = true;
				floorCollider->SetPosition(floorPosition);
				floorCollider->SetScale(floorSize);
				floorCollider->SetPhysicsObject(std::move(body));
				scene->AddObject(floorCollider);
			}
		}
	}

	static void AppendQuad(std::vector<fe::Vertex>& vertices, std::vector<unsigned int>& indices,
		const std::array<glm::vec3, 4>& points, const std::array<glm::vec2, 4>& uv) {
		const glm::vec3 normal = glm::normalize(glm::cross(points[1] - points[0], points[2] - points[0]));
		const unsigned int base = static_cast<unsigned int>(vertices.size());
		for (size_t i = 0; i < 4; ++i) {
			vertices.emplace_back(points[i].x, points[i].y, points[i].z,
				normal.x, normal.y, normal.z, uv[i].x, uv[i].y);
		}
		PushQuad(indices, base, base + 1, base + 2, base + 3);
	}

	void CreateOuterWall() {
		if (!scene) return;
		constexpr float wallHeight = 4.0f * 0.8f, wallThickness = 0.20f;
		constexpr float roofThickness = 0.08f, roofRun = 2.0f;
		const float roofRise = roofRun * std::tan(glm::radians(20.0f));
		constexpr int wallTextureCount = 3;
		const char* wallTextures[wallTextureCount] = {
			"resources/textures/wattle_daub_1.png", "resources/textures/wattle_daub_2.png",
			"resources/textures/wattle_daub_3.png"
		};
		int previousDaubTexture = -1;
		const float centerX = (floorMinX_ + floorMaxX_) * 0.5f;
		const float centerZ = (floorMinZ_ + floorMaxZ_) * 0.5f;
		const float width = floorMaxX_ - floorMinX_, depth = floorMaxZ_ - floorMinZ_;
		const float wallY = rangeGroundY_ + wallHeight * 0.5f;

		auto addWall = [&](const char* name, const glm::vec3& size, const glm::vec3& position) {
			auto wall = std::make_shared<fe::Object>();
			wall->name = name;
			wall->isStatic = true;
			wall->SetPosition(position);
			wall->SetScale(size);
			wall->boundingCenterOffset = glm::vec3(0.0f);
			wall->boundingRadius = glm::length(size * 0.5f);

			const fe::PlaneDirection directions[6] = {
				fe::PlaneDirection::Front, fe::PlaneDirection::Back,
				fe::PlaneDirection::Left, fe::PlaneDirection::Right,
				fe::PlaneDirection::Top, fe::PlaneDirection::Bottom
			};
			const int axisU[6] = {0, 0, 2, 2, 0, 0};
			const int axisV[6] = {1, 1, 1, 1, 2, 2};
			constexpr float tileWorldSize = 1.0f;
			struct TileBatch {
				std::vector<fe::Vertex> vertices;
				std::vector<unsigned int> indices;
			};
			std::array<TileBatch, 9> batches{}; // wallTextureCount(3) * 3; literal avoids captured-constexpr template issue

			for (int face = 0; face < 6; ++face) {
				const int uAxis = axisU[face], vAxis = axisV[face];
				const float faceWidth = size[uAxis], faceHeight = size[vAxis];
				const int columns = std::max(1, static_cast<int>(std::ceil(faceWidth / tileWorldSize)));
				const int rows = std::max(1, static_cast<int>(std::ceil(faceHeight / tileWorldSize)));
				for (int row = 0; row < rows; ++row) {
					for (int column = 0; column < columns; ++column) {
						const float u0 = column * tileWorldSize / faceWidth;
						const float u1 = std::min((column + 1) * tileWorldSize / faceWidth, 1.0f);
						const float v0 = row * tileWorldSize / faceHeight;
						const float v1 = std::min((row + 1) * tileWorldSize / faceHeight, 1.0f);
						auto tileMesh = fe::Primitives::GenerateCube({directions[face]}, fe::Primitives::defaultUVs);
						for (auto& vertex : tileMesh.vertices) {
							const float normalizedU = vertex.position[uAxis] + 0.5f;
							const float normalizedV = vertex.position[vAxis] + 0.5f;
							vertex.position[uAxis] = u0 + normalizedU * (u1 - u0) - 0.5f;
							vertex.position[vAxis] = v0 + normalizedV * (v1 - v0) - 0.5f;
						}

						// Select a texture and orientation independently for every tile.
						const auto choice = ChooseDaubTexture(previousDaubTexture);
						previousDaubTexture = choice.index;
						const float tileWidth = (u1 - u0) * faceWidth;
						const float tileHeight = (v1 - v0) * faceHeight;
						const float baseU = tileWidth / tileWorldSize, baseV = tileHeight / tileWorldSize;
						const float scaleU = choice.rotation % 2 ? baseV : baseU;
						const float scaleV = choice.rotation % 2 ? baseU : baseV;
						RotateTextureUVs(tileMesh, choice.rotation, scaleU, scaleV);

						// Batch identical texture/orientation choices to limit draw calls.
						auto& batch = batches[choice.index * 3 + (choice.rotation - 1)];
						const unsigned int offset = static_cast<unsigned int>(batch.vertices.size());
						batch.vertices.insert(batch.vertices.end(), tileMesh.vertices.begin(), tileMesh.vertices.end());
						for (unsigned int index : tileMesh.indices) batch.indices.push_back(index + offset);
					}
				}
			}

			for (int texture = 0; texture < wallTextureCount; ++texture) {
				for (int rotation = 1; rotation <= 3; ++rotation) {
					auto& batch = batches[texture * 3 + (rotation - 1)];
					if (batch.vertices.empty()) continue;
					fe::Mesh<> mesh(std::move(batch.vertices), std::move(batch.indices));
					mesh.loadTexture(wallTextures[texture], fe::TextureScaling::Nearest);
					wall->PushMesh(std::move(mesh));
				}
			}
			if (auto* physics = GetPhysicsFactory()) {
				auto body = physics->CreateObject(size, false);
				if (body) {
					body->SetPosition(position);
					wall->SetPhysicsObject(std::move(body));
				}
			}
			scene->AddObject(wall);
		};

		// The front and back walls close the corners; the side walls fit between them.
		addWall("OuterWallFront", {width + wallThickness, wallHeight, wallThickness}, {centerX, wallY, floorMaxZ_});
		addWall("OuterWallBack", {width + wallThickness, wallHeight, wallThickness}, {centerX, wallY, floorMinZ_});
		addWall("OuterWallLeft", {wallThickness, wallHeight, depth - wallThickness}, {floorMinX_, wallY, centerZ});
		addWall("OuterWallRight", {wallThickness, wallHeight, depth - wallThickness}, {floorMaxX_, wallY, centerZ});

		// A continuous ring slopes down towards the floor interior at 20 degrees.
		// It is raised by half its sloping length (the triangle's long side) and
		// shifted outward by half the slope run.
		const float roofOutwardOffset = roofRun * 0.5f;
		const float outerHalfX = (width + wallThickness) * 0.5f + roofOutwardOffset;
		const float outerHalfZ = (depth + wallThickness) * 0.5f + roofOutwardOffset;
		const float innerHalfX = outerHalfX - roofRun, innerHalfZ = outerHalfZ - roofRun;
		const float slopeLength = std::sqrt(roofRun * roofRun + roofRise * roofRise);
		const float roofLift = slopeLength * 0.2f;
		const float roofCenterY = wallHeight + roofLift;
		const float outerTopY = roofCenterY + roofThickness * 0.5f;
		const float outerBottomY = roofCenterY - roofThickness * 0.5f;
		std::array<glm::vec3, 4> outerTop{{
			{-outerHalfX, outerTopY, -outerHalfZ}, {-outerHalfX, outerTopY, outerHalfZ},
			{outerHalfX, outerTopY, outerHalfZ}, {outerHalfX, outerTopY, -outerHalfZ}
		}};
		std::array<glm::vec3, 4> innerTop{{
			{-innerHalfX, outerTopY - roofRise, -innerHalfZ}, {-innerHalfX, outerTopY - roofRise, innerHalfZ},
			{innerHalfX, outerTopY - roofRise, innerHalfZ}, {innerHalfX, outerTopY - roofRise, -innerHalfZ}
		}};
		auto outerBottom = outerTop, innerBottom = innerTop;
		for (size_t i = 0; i < 4; ++i) {
			outerBottom[i].y = outerBottomY;
			innerBottom[i].y = outerBottomY - roofRise;
		}

		std::vector<fe::Vertex> wideVertices, edgeVertices;
		std::vector<unsigned int> wideIndices, edgeIndices;
		const std::array<glm::vec2, 4> edgeUV{{{0.0f, 0.0f}, {0.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}}};
		for (size_t i = 0; i < 4; ++i) {
			const size_t next = (i + 1) % 4;
			const float edgeLength = glm::length(glm::vec2(
				outerTop[next].x - outerTop[i].x, outerTop[next].z - outerTop[i].z));
			AppendQuad(wideVertices, wideIndices,
				std::array<glm::vec3, 4>{outerTop[i], outerTop[next], innerTop[next], innerTop[i]},
				std::array<glm::vec2, 4>{{{0.0f, 0.0f}, {edgeLength, 0.0f}, {edgeLength, slopeLength}, {0.0f, slopeLength}}});
			AppendQuad(wideVertices, wideIndices,
				std::array<glm::vec3, 4>{outerBottom[i], innerBottom[i], innerBottom[next], outerBottom[next]},
				std::array<glm::vec2, 4>{{{0.0f, 0.0f}, {0.0f, slopeLength}, {edgeLength, slopeLength}, {edgeLength, 0.0f}}});
			AppendQuad(edgeVertices, edgeIndices,
				std::array<glm::vec3, 4>{outerTop[i], outerBottom[i], outerBottom[next], outerTop[next]}, edgeUV);
			AppendQuad(edgeVertices, edgeIndices,
				std::array<glm::vec3, 4>{innerTop[i], innerTop[next], innerBottom[next], innerBottom[i]}, edgeUV);
		}

		const fe::ImageData shingleImage = fe::ImageLoader::Load("resources/textures/wooden_shingles.png", 4);
		fe::Mesh<> wideMesh(std::move(wideVertices), std::move(wideIndices));
		if (shingleImage.pixels.empty()) wideMesh.loadTexture("resources/textures/wooden_shingles.png", fe::TextureScaling::Nearest);
		else wideMesh.loadTexture(shingleImage, fe::TextureScaling::Nearest);
		fe::Mesh<> edgeMesh(std::move(edgeVertices), std::move(edgeIndices));
		edgeMesh.loadTexture(MakeSolidColorImage(AverageImageColor(shingleImage)), fe::TextureScaling::Nearest);

		auto roof = std::make_shared<fe::Object>();
		roof->name = "OuterRoof";
		roof->isStatic = true;
		roof->SetPosition({centerX, rangeGroundY_, centerZ});
		roof->boundingCenterOffset = {0.0f, roofCenterY, 0.0f};
		roof->boundingRadius = glm::length(glm::vec3(outerHalfX, wallHeight * 0.5f, outerHalfZ));
		roof->PushMesh(std::move(wideMesh));
		roof->PushMesh(std::move(edgeMesh));
		scene->AddObject(roof);
	}

	static fe::ImageData MakeSkyTexture() {
		fe::ImageData image;
		image.width = 64;
		image.height = 64;
		image.channels = 4;
		image.pixels.resize(static_cast<size_t>(image.width) * image.height * image.channels);
		auto toByte = [](float value) {
			return static_cast<unsigned char>(std::lround(glm::clamp(value, 0.0f, 1.0f) * 255.0f));
		};
		for (int y = 0; y < image.height; ++y) {
			const float t = static_cast<float>(y) / static_cast<float>(image.height - 1);
			const glm::vec3 color = glm::mix(glm::vec3(0.20f, 0.45f, 0.85f), glm::vec3(0.55f, 0.78f, 1.0f), t);
			for (int x = 0; x < image.width; ++x) {
				const size_t i = (static_cast<size_t>(y) * image.width + x) * image.channels;
				image.pixels[i] = toByte(color.r);
				image.pixels[i + 1] = toByte(color.g);
				image.pixels[i + 2] = toByte(color.b);
				image.pixels[i + 3] = 255;
			}
		}
		return image;
	}

	void CreateSky() {
		if (!scene || sky_) return;
		const float centerX = (floorMinX_ + floorMaxX_) * 0.5f;
		const float centerZ = (floorMinZ_ + floorMaxZ_) * 0.5f;
		const float width = floorMaxX_ - floorMinX_, depth = floorMaxZ_ - floorMinZ_;
		constexpr float skyMargin = skyMargin_;
		constexpr float skyHeight = 64.0f;
		const float skyWidth = width + skyMargin * 2.0f, skyDepth = depth + skyMargin * 2.0f;
		const float skyCenterY = rangeGroundY_ + skyHeight * 0.5f;
		auto skyMesh = fe::Primitives::GenerateCube(
			{fe::PlaneDirection::Top, fe::PlaneDirection::Front, fe::PlaneDirection::Back,
				fe::PlaneDirection::Left, fe::PlaneDirection::Right}, fe::Primitives::defaultUVs);
		skyMesh.loadTexture(MakeSkyTexture(), fe::TextureScaling::Linear);
		sky_ = AddMeshObject("Sky", std::move(skyMesh), glm::vec3(1.0f), {centerX, skyCenterY, centerZ});
		sky_->SetScale({skyWidth, skyHeight, skyDepth});
		sky_->reverseWinding = true;
		sky_->boundingCenterOffset = glm::vec3(0.0f);
		sky_->boundingRadius = glm::length(glm::vec3(skyWidth * 0.5f, skyHeight * 0.5f, skyDepth * 0.5f));
	}

	void CreateLocalClouds() {
		if (!scene) return;
		// Match the sky's bounds exactly: the clouds occupy the same limited
		// area and fade inside the outer 800-unit margin.
		localClouds_.Create(*scene,
			{floorMinX_ - skyMargin_ + 200.0f, floorMinZ_ - skyMargin_ + 200.0f},
			{floorMaxX_ + skyMargin_ - 200.0f, floorMaxZ_ + skyMargin_ - 200.0f},
			rangeGroundY_ + 52.0f, LocalClouds::Settings{});
	}

	void CreateShootingRange() {
		if (!scene || rangeCreated_) return;
		rangeCreated_ = true;
		rangeGroundY_ = playerSpawn.y - 1.0f;
		rangeCenter_ = playerSpawn + glm::vec3(0.0f, 1.4f, -6.0f);
		const glm::vec3 iron{0.16f, 0.18f, 0.20f};
		for (size_t i = 0; i < rangeLanes_.size(); ++i) {
			const int laneNumber = static_cast<int>(i), lanePosition = laneNumber == 4 ? -1 : laneNumber;
			auto& lane = rangeLanes_[i];
			lane.z = rangeCenter_.z + (lanePosition - 2) * targetLaneSpacing_;
			lane.targetY = rangeCenter_.y + ((laneNumber % 3) - 1) * 0.35f;
			lane.railY = lane.targetY + 0.85f;
			const float leftX = rangeCenter_.x - rangeBoxCenterOffset_, rightX = rangeCenter_.x + rangeBoxCenterOffset_;
			CreateRangeBox("TargetBoxLeft" + std::to_string(i), {leftX, lane.targetY, lane.z}, -1);
			CreateRangeBox("TargetBoxRight" + std::to_string(i), {rightX, lane.targetY, lane.z}, 1);
			AddRangeSegment(("TargetRail" + std::to_string(i)).c_str(), iron,
				{leftX - rangeBoxHalfWidth_, lane.railY, lane.z}, {rightX + rangeBoxHalfWidth_, lane.railY, lane.z}, 0.065f);
		}
		CreateFloor();
		CreateOuterWall();
	}

	static fe::xr::OpenXR::Hand XRHand(size_t index) { return index == 0 ? fe::xr::OpenXR::Hand::Left : fe::xr::OpenXR::Hand::Right; }

	static glm::quat RotationFromTo(const glm::vec3& from, const glm::vec3& to) {
		const float fromLen = glm::length(from), toLen = glm::length(to);
		if (fromLen < 1e-6f || toLen < 1e-6f) return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
		const glm::vec3 f = from / fromLen, t = to / toLen;
		const float c = glm::clamp(glm::dot(f, t), -1.0f, 1.0f);
		if (c > 0.9999f) return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
		if (c < -0.9999f) {
			glm::vec3 axis = glm::cross(glm::vec3(1.0f, 0.0f, 0.0f), f);
			if (glm::dot(axis, axis) < 1e-6f) axis = glm::cross(glm::vec3(0.0f, 1.0f, 0.0f), f);
			return glm::angleAxis(3.14159265359f, glm::normalize(axis));
		}
		return glm::angleAxis(std::acos(c), glm::normalize(glm::cross(f, t)));
	}

	static glm::quat IntegrateOrientation(const glm::quat& orientation, const glm::vec3& angularVelocity, float dt) {
		const float speed = glm::length(angularVelocity);
		if (speed < 1e-5f || dt <= 0.0f) return orientation;
		return glm::normalize(glm::angleAxis(speed * dt, angularVelocity / speed) * orientation);
	}

	static bool SegmentIntersectsAABB(const glm::vec3& p0, const glm::vec3& p1, const glm::vec3& bmin, const glm::vec3& bmax) {
		const glm::vec3 d = p1 - p0;
		float tmin = 0.0f, tmax = 1.0f;
		for (int axis = 0; axis < 3; ++axis) {
			const float dir = d[axis], origin = p0[axis];
			if (std::abs(dir) < 1e-6f) {
				if (origin < bmin[axis] || origin > bmax[axis]) return false;
			} else {
				const float inv = 1.0f / dir;
				float t1 = (bmin[axis] - origin) * inv, t2 = (bmax[axis] - origin) * inv;
				if (t1 > t2) std::swap(t1, t2);
				tmin = std::max(tmin, t1);
				tmax = std::min(tmax, t2);
				if (tmin > tmax) return false;
			}
		}
		return true;
	}

	static bool SegmentTriangleHit(const glm::vec3& p0, const glm::vec3& p1, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c, float& hitT) {
		const glm::vec3 direction = p1 - p0, edge1 = b - a, edge2 = c - a, pvec = glm::cross(direction, edge2);
		const float determinant = glm::dot(edge1, pvec);
		if (std::abs(determinant) < 1e-7f) return false;
		const float invDet = 1.0f / determinant;
		const glm::vec3 tvec = p0 - a;
		const float u = glm::dot(tvec, pvec) * invDet;
		if (u < 0.0f || u > 1.0f) return false;
		const glm::vec3 qvec = glm::cross(tvec, edge1);
		const float v = glm::dot(direction, qvec) * invDet;
		if (v < 0.0f || u + v > 1.0f) return false;
		const float t = glm::dot(edge2, qvec) * invDet;
		if (t < 0.0f || t > 1.0f) return false;
		hitT = t;
		return true;
	}

	static bool PointInsideTarget(const glm::vec3& point, float radius, float halfThickness) {
		constexpr int sides = 32;
		constexpr float pi = 3.14159265359f, epsilon = 1e-4f;
		const float apothem = radius * std::cos(pi / sides);
		for (int i = 0; i < sides; ++i) {
			const float angle = 2.0f * pi * (static_cast<float>(i) + 0.5f) / sides;
			if (point.x * std::cos(angle) + point.y * std::sin(angle) > apothem + epsilon) return false;
		}
		return std::abs(point.z) <= halfThickness + epsilon;
	}

	static void SetObjectAlpha(fe::Object& object, float alpha) {
		alpha = glm::clamp(alpha, 0.0f, 1.0f);
		object.visible = alpha > 0.0f;
		for (auto& mesh : object.meshes) {
			const glm::vec4 color = mesh->GetColor();
			mesh->SetColor(glm::vec4(color.r, color.g, color.b, alpha));
			mesh->SetHasTransparency(alpha < 0.999f);
		}
		for (auto& child : object.children) SetObjectAlpha(*child, alpha);
	}

	float FadeAlpha(float remaining) const { return fadeDuration_ > 0.0f ? remaining / fadeDuration_ : 0.0f; }
	void BeginFade(FadeState& f) const { if (!f.fading) { f.fading = true; f.fadeRemaining = fadeDuration_; } }
	void StepFade(FadeState& f, float dt) const {
		f.fadeRemaining = std::max(0.0f, f.fadeRemaining - dt);
		f.alpha = FadeAlpha(f.fadeRemaining);
	}

	template <typename T, typename DeadFn, typename CleanFn>
	static void Prune(std::vector<T>& items, DeadFn dead, CleanFn clean) {
		for (size_t i = 0; i < items.size();) {
			if (!dead(items[i])) { ++i; continue; }
			clean(items[i]);
			items.erase(items.begin() + static_cast<ptrdiff_t>(i));
		}
	}

	TargetState* FindTarget(size_t id) {
		for (auto& t : targets_) if (t.object && t.id == id) return &t;
		return nullptr;
	}

	void HandleXRButtons() {
		auto& xr = GetOpenXR();
		if (xr.ConsumeButtonPress(fe::xr::OpenXR::Button::Y)) {
#ifdef __EMSCRIPTEN__
			EM_ASM({
				var fn = (typeof window !== 'undefined')
					? (window.FenixWebXR && window.FenixWebXR.reloadGame
						? function () { return window.FenixWebXR.reloadGame(); }
						: (window.reloadGame ? function () { return window.reloadGame(); } : null))
					: null;
				if (fn) Promise.resolve().then(fn).catch(function (err) { console.error('Y hot reload failed:', err); });
				else if (typeof window !== 'undefined') window.location.reload();
			});
			fe::Log("[SuperShot] Y pressed: triggering web hot reload");
#else
			fe::Log("[SuperShot] Y pressed: hot reload is only available in WebXR builds");
#endif
		}
		if (xr.ConsumeButtonPress(fe::xr::OpenXR::Button::X)) {
#ifdef FE_INCLUDE_WEBXR
			if (!GetOpenXR().IsSessionRunning()) {
				// X enters immersive AR on WebXR (with a VR fallback if the
				// browser has no immersive-ar support).
				EnableAR();
				fe::Log("[SuperShot] X pressed: requesting WebXR AR session");
				return;
			}
#endif
			if (IsPassthroughSupported()) {
				TogglePassthrough();
				fe::Log(std::string("[SuperShot] X pressed: passthrough ") + (IsPassthroughEnabled() ? "on" : "off"));
			} else {
				fe::Log("[SuperShot] X pressed: passthrough not supported by runtime");
			}
		}
	}

	void UpdateControllerCubes(float dt) {
		const auto input = GetWorldInputState();
		HandleXRButtons();
		const glm::vec3 gripPos[2] = {input.leftGripPosition, input.rightGripPosition};
		const glm::quat gripRot[2] = {input.leftGripOrientation, input.rightGripOrientation};
		const bool poseActive[2] = {input.leftGripPoseActive, input.rightGripPoseActive};
		const float gripValues[2] = {input.leftGripValue, input.rightGripValue};
		auto& xr = GetOpenXR();
		const bool gripDown[2] = {xr.IsGripPressed(fe::xr::OpenXR::Hand::Left), xr.IsGripPressed(fe::xr::OpenXR::Hand::Right)};
		const float cubeExtent = 0.08f;

		auto findTouched = [&](const glm::vec3& pos, float scale) {
			std::shared_ptr<fe::Object> best;
			float bestDist = std::numeric_limits<float>::max();
			for (const auto& object : grabbable_) {
				if (!object) continue;
				const float dist = glm::length(pos - object->state.position);
				if (dist <= cubeExtent * scale + ballRadius_ * object->state.scale.x && dist < bestDist) { best = object; bestDist = dist; }
			}
			return best;
		};

		const glm::quat handRotationOffset = glm::angleAxis(glm::radians(-90.0f), glm::vec3(1.0f, 0.0f, 0.0f));
		for (size_t i = 0; i < 2; ++i) {
			auto& hand = hands_[i];
			if (!poseActive[i]) {
				hand.hasPrev = false;
				hand.velocity = hand.angularVelocity = glm::vec3(0.0f);
			} else {
				if (hand.hasPrev && dt > 1e-5f) {
					hand.velocity = glm::mix(hand.velocity, (gripPos[i] - hand.prevPos) / dt, 0.75f);
					glm::quat delta = gripRot[i] * glm::inverse(hand.prevRot);
					if (delta.w < 0.0f) delta = -delta;
					const float angle = 2.0f * std::acos(std::clamp(delta.w, -1.0f, 1.0f));
					const glm::vec3 axis(delta.x, delta.y, delta.z);
					const float axisLength = glm::length(axis);
					hand.angularVelocity = (axisLength > 1e-6f && angle > 1e-6f)
						? glm::mix(hand.angularVelocity, axis / axisLength * (angle / dt), 0.5f) : glm::vec3(0.0f);
				}
				hand.prevPos = gripPos[i];
				hand.prevRot = gripRot[i];
				hand.hasPrev = true;
			}

			if (hand.cube) {
				const bool followsModel = handModels_[i] && handModels_[i]->IsLoaded();
				hand.cube->visible = (i == 1) && poseActive[i] && !followsModel;
				if (poseActive[i]) {
					hand.cube->SetPosition(gripPos[i]);
					hand.cube->SetOrientation(gripRot[i]);
					const bool holding = grabbed_ && grabbedHand_ == static_cast<int>(i);
					const bool hit = holding || findTouched(gripPos[i], hand.scale) != nullptr;
					if (hit && !holding) {
						hand.scale = std::min(hand.scale + 0.2f * dt, 1.35f);
						if (!hand.touching) xr.TriggerHaptic(XRHand(i), 0.25f, 0.05f);
					} else if (!hit) {
						hand.scale = std::max(hand.scale - 0.5f * dt, 1.0f);
					}
					hand.touching = hit;
					hand.cube->SetScale(glm::vec3(hand.scale));
				} else {
					hand.touching = false;
				}
			}

			auto& model = handModels_[i];
			if (model && model->IsLoaded()) {
				auto handRoot = model->GetRoot();
				handRoot->visible = (i == 1) && poseActive[i];
				if (poseActive[i]) {
					handRoot->SetPosition(gripPos[i]);
					handRoot->SetOrientation(gripRot[i] * handRotationOffset);
					handRoot->SetScale(i == 0 ? glm::vec3(-handScale_, handScale_, handScale_) : glm::vec3(handScale_));
					handRoot->modelMatrixDirty = true;
				}
				model->SetGrip(gripValues[i]);
			}
		}

		const bool useAim = input.rightAimPoseActive;
		const glm::vec3 aimPos = useAim ? input.rightAimPosition : gripPos[1];
		const glm::quat aimRot = useAim ? input.rightAimOrientation : gripRot[1];
		UpdateBow(dt, input, gripPos, gripRot, poseActive, gripDown, aimPos, aimRot, useAim || poseActive[1]);

		if (grabbed_) {
			const size_t i = static_cast<size_t>(grabbedHand_);
			if (!gripDown[i] || !poseActive[i]) ReleaseGrabbedObject();
			return;
		}
		for (size_t i = 0; i < 2; ++i) {
			if (!gripDown[i] || !poseActive[i] || (i == 1 && bowRod_ && bowRod_->visible)) continue;
			if (auto object = findTouched(gripPos[i], hands_[i].scale)) {
				GrabObject(object, static_cast<int>(i), gripPos[i], gripRot[i]);
				break;
			}
		}
	}

	void UpdateBow(float dt, const fe::xr::OpenXR::InputState& input,
		const glm::vec3 gripPos[2], const glm::quat gripRot[2], const bool poseActive[2], const bool gripDown[2],
		const glm::vec3& rightAimPos, const glm::quat& rightAimRot, bool rightAimActive) {
		(void)dt;
		(void)gripRot;
		(void)rightAimRot;
		if (!bowRod_) return;
		auto& xr = GetOpenXR();
		const bool rightGripNow = gripDown[1];
		const bool rightGripPressed = rightGripNow && !bowRightGripWasDown_;
		const bool rightGripReleased = !rightGripNow && bowRightGripWasDown_;
		const bool rightPoseActive = poseActive[1] || rightAimActive;
		const glm::vec3 rightPos = poseActive[1] ? gripPos[1] : rightAimPos;
		const bool leftActive = poseActive[0];
		bowRod_->visible = leftActive;

		if (!leftActive) {
			if (rightGripPressed) fe::Log("[SuperShot] Right grip/trigger pressed but left hand/bow not active");
			if (rightGripReleased) fe::Log("[SuperShot] Right grip/trigger released (left hand/bow not active)");
			StopBowDrawSound();
			bowGrabbed_ = false;
			bowPull_ = bowGrabPullOffset_ = 0.0f;
			bowHapticLastStep_ = 0;
			bowRightGripWasDown_ = rightGripNow;
			if (bowArrow_) bowArrow_->visible = false;
			return;
		}

		const glm::quat bowAimRot = (input.leftAimPoseActive ? input.leftAimOrientation : gripRot[0]) * glm::angleAxis(glm::radians(18.0f), glm::vec3(0.0f, 1.0f, 0.0f));
		const glm::vec3 forwardDir = glm::normalize(bowAimRot * glm::vec3(0.0f, 0.0f, -1.0f)), backDir = -forwardDir;
		const glm::vec3 upDir = glm::normalize(bowAimRot * glm::vec3(0.0f, 1.0f, 0.0f));
		const glm::quat pointerOrient = bowAimRot * glm::angleAxis(glm::radians(180.0f), glm::vec3(0.0f, 1.0f, 0.0f));
		const glm::vec3 bowCenter = gripPos[0] + upDir * (-0.02f), nockRest = bowCenter + forwardDir * (-0.045f);
		const glm::vec3 arrowRestPos = nockRest + forwardDir * (arrowLength_ * 0.5f);
		constexpr float bowCurve = -0.045f;

		auto distToSegment = [&](const glm::vec3& p) {
			const glm::vec3 a = arrowRestPos - forwardDir * (arrowLength_ * 0.5f), b = arrowRestPos + forwardDir * (arrowLength_ * 0.5f), ab = b - a;
			const float ab2 = glm::dot(ab, ab);
			const float t = ab2 > 1e-6f ? std::clamp(glm::dot(p - a, ab) / ab2, 0.0f, 1.0f) : 0.0f;
			return glm::length(p - (a + ab * t));
		};

		if (rightGripPressed) {
			fe::Log("[SuperShot] Right grip/trigger pressed (bowHandActive=" + std::to_string(rightPoseActive ? 1 : 0)
				+ ", gripPose=" + std::to_string(poseActive[1] ? 1 : 0) + ", aimPose=" + std::to_string(rightAimActive ? 1 : 0)
				+ ", trigger=" + std::to_string(xr.IsButtonHeld(fe::xr::OpenXR::Button::RightTrigger) ? 1 : 0) + ")");
		}
		if (rightGripReleased)
			fe::Log("[SuperShot] Right grip/trigger released (bowGrabbed=" + std::string(bowGrabbed_ ? "1" : "0") + ", pull=" + std::to_string(bowPull_) + ")");

		if (bowGrabbed_ && (!rightPoseActive || !rightGripNow)) {
			StopBowDrawSound();
			if (bowPull_ >= bowMinPullToFire_) {
				fe::Log("[SuperShot] Bow shoot release (pull=" + std::to_string(bowPull_) + ")");
				FireArrow(arrowRestPos + backDir * bowPull_, forwardDir, bowMaxPull_ > 0.0f ? bowPull_ / bowMaxPull_ : 0.0f);
			} else {
				fe::Log("[SuperShot] Bow released without firing (pull=" + std::to_string(bowPull_) + ")");
				xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.0f, 0.0f);
				xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.0f, 0.0f);
			}
			bowGrabbed_ = false;
			bowPull_ = bowGrabPullOffset_ = 0.0f;
			bowHapticLastStep_ = 0;
		}

		if (!bowGrabbed_) {
			const bool rightCanGrab = rightPoseActive && rightGripNow && !grabbed_;
			if (rightGripPressed && !rightCanGrab)
				fe::Log(!rightPoseActive ? "[SuperShot] Bow grab blocked: right hand pose not active"
					: (grabbed_ ? "[SuperShot] Bow grab blocked: other object already grabbed" : "[SuperShot] Bow grab blocked"));
			if (rightCanGrab) {
				const float grabDist = distToSegment(rightPos), tipDist = glm::length(rightPos - bowCenter), nockDist = glm::length(rightPos - nockRest);
				if (rightGripPressed)
					fe::Log("[SuperShot] Bow grab attempt: segDist=" + std::to_string(grabDist) + " tipDist=" + std::to_string(tipDist)
						+ " nockDist=" + std::to_string(nockDist) + " radius=" + std::to_string(bowGrabRadius_));
				const bool inRange = grabDist < bowGrabRadius_ || tipDist < bowGrabRadius_ || nockDist < bowGrabRadius_ * 0.75f;
				if (inRange && rightGripNow) {
					bowGrabbed_ = true;
					bowGrabPullOffset_ = glm::dot(rightPos - nockRest, backDir);
					bowPull_ = 0.0f;
					bowHapticLastStep_ = 0;
					fe::Log("[SuperShot] Bow GRABBED");
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.18f, 0.04f);
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.12f, 0.03f);
				} else if (rightGripPressed) {
					fe::Log("[SuperShot] Bow grab missed (out of range)");
				}
			}
		} else {
			bowPull_ = std::clamp(glm::dot(rightPos - nockRest, backDir) - bowGrabPullOffset_, 0.0f, bowMaxPull_);
			const float pullRatio = bowMaxPull_ > 0.0f ? bowPull_ / bowMaxPull_ : 0.0f;
			if (bowPull_ >= bowMinPullToFire_) StartBowDrawSound();
			else StopBowDrawSound();
			if (bowPull_ > 0.0f) {
				const int pullStep = static_cast<int>(std::floor(bowPull_ / bowHapticStep_));
				if (pullStep != bowHapticLastStep_) {
					bowHapticLastStep_ = pullStep;
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.35f + 0.65f * pullRatio * pullRatio, 0.04f);
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.08f + 0.12f * pullRatio, 0.03f);
				} else {
					const float tension = pullRatio * pullRatio;
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.01f + 0.10f * tension, 1.0f);
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.02f + 0.18f * tension, 1.0f);
				}
			} else {
				bowHapticLastStep_ = 0;
			}
		}

		bowRightGripWasDown_ = rightGripNow;
		bowRod_->SetPosition(bowCenter);
		bowRod_->SetOrientation(pointerOrient);
		bowRod_->SetScale(glm::vec3(1.0f));
		bowRod_->visible = leftActive;
		if (bowGrip_) bowGrip_->SetScale(glm::vec3(0.03f, 0.12f, 0.03f));

		const float halfLength = bowRodLength_ * 0.5f;
		const glm::vec3 nockLocal(0.0f, 0.0f, bowCurve - bowPull_);
		for (int s = 0; s < 2; ++s) {
			const float y = (s == 0 ? 1.0f : -1.0f) * halfLength;
			const glm::vec3 mid(0.0f, y * 0.5f, bowCurve * 0.25f), tip(0.0f, y, bowCurve);
			SetSegment(bowLimbParts_[s * 2], glm::vec3(0.0f), mid, 0.022f);
			SetSegment(bowLimbParts_[s * 2 + 1], mid, tip, 0.022f);
			SetSegment(bowStringParts_[s], tip, nockLocal, 0.006f);
		}

		if (bowArrow_) {
			bowArrow_->SetPosition(arrowRestPos + backDir * bowPull_);
			bowArrow_->SetOrientation(pointerOrient);
			bowArrow_->SetScale(glm::vec3(1.0f));
			bowArrow_->visible = leftActive;
		}
	}

	void BeginScreenCharge(bool touch) {
		if (GetOpenXR().IsSessionRunning() || screenChargeActive_) return;
		screenChargeActive_ = true;
		screenChargeTouch_ = touch;
		screenChargeTime_ = 0.0f;
		screenPull_ = 0.0f;
	}

	void CancelScreenCharge() {
		if (!screenChargeActive_) return;
		screenChargeActive_ = false;
		screenChargeTime_ = 0.0f;
		screenPull_ = 0.0f;
		StopBowDrawSound();
	}

	void ReleaseScreenCharge() {
		if (!screenChargeActive_) return;
		const float chargeRatio = std::clamp(screenChargeTime_ / screenChargeDuration_, 0.0f, 1.0f);
		screenChargeActive_ = false;
		screenChargeTime_ = 0.0f;
		screenPull_ = 0.0f;
		StopBowDrawSound();
		// Even a quick tap fires a weak arrow; holding charges up to full power.
		FireDesktopArrow(std::max(0.12f, chargeRatio));
	}

	void UpdateScreenBow(float dt) {
		if (!bowRod_ || !camera) return;
		if (screenChargeActive_) {
			screenChargeTime_ += std::max(0.0f, dt);
			screenPull_ = std::clamp(screenChargeTime_ / screenChargeDuration_, 0.0f, 1.0f) * bowMaxPull_;
		} else {
			screenChargeTime_ = 0.0f;
			screenPull_ = 0.0f;
		}
		if (screenChargeActive_ && screenPull_ >= bowMinPullToFire_) StartBowDrawSound();
		else StopBowDrawSound();

		// Orient the bow so its local +Z points along the camera's aim and +Y is screen up.
		const glm::vec3 forwardDir = glm::normalize(camera->front);
		glm::vec3 rightDir = glm::cross(forwardDir, glm::vec3(0.0f, 1.0f, 0.0f));
		if (glm::length(rightDir) < 1e-4f) rightDir = glm::cross(forwardDir, camera->up);
		rightDir = glm::normalize(rightDir);
		const glm::vec3 upDir = glm::normalize(glm::cross(rightDir, forwardDir));
		const glm::quat screenAimRot = glm::quat(glm::mat3(-rightDir, upDir, forwardDir));
		const glm::vec3 backDir = -forwardDir;
		const glm::vec3 bowCenter = camera->GetPos() + forwardDir * 0.55f + rightDir * 0.16f - upDir * 0.16f;
		const glm::vec3 nockRest = bowCenter - forwardDir * 0.045f;
		const glm::vec3 arrowRestPos = nockRest + forwardDir * (arrowLength_ * 0.5f);
		constexpr float bowCurve = -0.045f;

		bowRod_->SetPosition(bowCenter);
		bowRod_->SetOrientation(screenAimRot);
		bowRod_->SetScale(glm::vec3(1.0f));
		bowRod_->visible = true;
		if (bowGrip_) bowGrip_->SetScale(glm::vec3(0.024f, 0.12f, 0.036f));

		const float halfLength = bowRodLength_ * 0.5f;
		const glm::vec3 nockLocal(0.0f, 0.0f, bowCurve - screenPull_);
		for (int s = 0; s < 2; ++s) {
			const float y = (s == 0 ? 1.0f : -1.0f) * halfLength;
			const glm::vec3 mid(0.0f, y * 0.5f, bowCurve * 0.25f), tip(0.0f, y, bowCurve);
			SetSegment(bowLimbParts_[s * 2], glm::vec3(0.0f), mid, 0.022f);
			SetSegment(bowLimbParts_[s * 2 + 1], mid, tip, 0.022f);
			SetSegment(bowStringParts_[s], tip, nockLocal, 0.006f);
		}

		if (bowArrow_) {
			bowArrow_->SetPosition(arrowRestPos + backDir * screenPull_);
			bowArrow_->SetOrientation(screenAimRot);
			bowArrow_->SetScale(glm::vec3(1.0f));
			bowArrow_->visible = true;
		}
	}

	bool SweepArrowTarget(const ArrowShot& arrow, const TargetState& target, float& hitT, glm::vec3& hitLocal) const {
		if (!arrow.object || !target.object || target.object->meshes.empty()) return false;
		const glm::vec3 localTip(0.0f, 0.0f, arrowLength_ * 0.5f);
		const glm::vec3 previousTip = arrow.prevPos + arrow.prevOrientation * localTip;
		const glm::vec3 currentTip = arrow.object->state.position + arrow.object->state.orientation * localTip;
		const glm::vec3 p0 = glm::inverse(target.prevOrientation) * (previousTip - target.prevPos);
		const glm::vec3 p1 = glm::inverse(target.object->state.orientation) * (currentTip - target.object->state.position);
		const float broadXY = targetRadius_ + arrowRadius_, broadZ = targetThickness_ * 0.5f + arrowRadius_;
		if (!SegmentIntersectsAABB(p0, p1, glm::vec3(-broadXY, -broadXY, -broadZ), glm::vec3(broadXY, broadXY, broadZ))) return false;

		float bestT = 1.1f;
		bool found = false;
		for (const auto& mesh : target.object->meshes) {
			std::vector<glm::vec3> vertices;
			mesh->GetPositions(vertices);
			const auto& indices = mesh->GetIndices();
			for (size_t i = 0; i + 2 < indices.size(); i += 3) {
				float candidateT = 0.0f;
				if (SegmentTriangleHit(p0, p1, vertices[indices[i]], vertices[indices[i + 1]], vertices[indices[i + 2]], candidateT) && candidateT < bestT) {
					bestT = candidateT;
					found = true;
				}
			}
		}
		if (!found) {
			if (!PointInsideTarget(p1, targetRadius_, targetThickness_ * 0.5f)) return false;
			bestT = 1.0f;
		}
		hitT = bestT;
		hitLocal = p0 + (p1 - p0) * bestT;
		return true;
	}

	void AttachArrow(ArrowShot& arrow, TargetState& target, const glm::vec3& hitLocal) {
		if (!arrow.object || !target.object) return;
		const glm::vec3 targetPosition = target.object->state.position;
		const glm::quat targetOrientation = target.object->state.orientation;
		const glm::vec3 hitWorld = targetPosition + targetOrientation * hitLocal;
		triggerShockwave(hitWorld);
		const glm::quat arrowOrientation = arrow.object->state.orientation;
		const glm::vec3 arrowCenter = hitWorld - arrowOrientation * glm::vec3(0.0f, 0.0f, arrowLength_ * 0.5f);
		const glm::vec3 incomingVelocity = arrow.velocity;

		if (!target.fading) {
			target.fading = true;
			target.fadeRemaining = fadeDuration_;
			target.alpha = 1.0f;
		}
		target.attachedToRod = false;
		target.object->isStatic = false;
		target.velocity += incomingVelocity * (arrowMass_ / targetMass_) * momentumTransfer_;
		target.angularVelocity += glm::cross(hitWorld - targetPosition, incomingVelocity) * (arrowMass_ / targetMass_) * 0.5f;
		const float spin = glm::length(target.angularVelocity);
		if (spin > 8.0f) target.angularVelocity = target.angularVelocity / spin * 8.0f;

		arrow.stuck = true;
		audio_.play("arrow_impact", fe::Random::NextFloat(0.9f, 1.1f));
		arrow.targetId = target.id;
		arrow.velocity = glm::vec3(0.0f);
		arrow.attachmentLocalPos = glm::inverse(targetOrientation) * (arrowCenter - targetPosition);
		arrow.attachmentLocalOrientation = glm::inverse(targetOrientation) * arrowOrientation;
		arrow.object->SetPosition(arrowCenter);
		arrow.object->SetOrientation(arrowOrientation);
		arrow.prevPos = arrowCenter;
		arrow.prevOrientation = arrowOrientation;
		arrow.fading = true;
		arrow.fadeRemaining = target.fadeRemaining;
		arrow.alpha = FadeAlpha(arrow.fadeRemaining);
		SetObjectAlpha(*arrow.object, arrow.alpha);
		SetObjectAlpha(*target.object, target.alpha);
		auto& xr = GetOpenXR();
		xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.4f, 0.04f);
		xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.2f, 0.03f);
	}

	void FireDesktopArrow(float power = 1.0f) {
		if (!camera) return;
		StopBowDrawSound();
		FireArrow(camera->GetPos() + camera->front * 0.5f, camera->front, power);
	}

	void FireArrow(const glm::vec3& spawnPos, const glm::vec3& dir, float pullRatio) {
		pullRatio = std::clamp(pullRatio, 0.0f, 1.0f);
		if (pullRatio <= 0.01f || glm::length(dir) < 1e-6f) return;
		audio_.play("bow_release", fe::Random::NextFloat(0.9f, 1.1f));
		const glm::vec3 aimDir = glm::normalize(dir);
		auto arrow = MakeArrowObject("Arrow", spawnPos);
		arrow->isStatic = false;
		arrow->SetScale(glm::vec3(1.0f));
		arrow->SetOrientation(RotationFromTo(glm::vec3(0.0f, 0.0f, 1.0f), aimDir));

		ArrowShot shot;
		shot.object = arrow;
		shot.prevPos = spawnPos;
		shot.prevOrientation = arrow->state.orientation;
		shot.velocity = aimDir * (10.0f + (arrowMaxSpeed_ - 10.0f) * pullRatio * pullRatio);
		shot.life = arrowLifeSeconds_;
		arrows_.push_back(std::move(shot));
		auto& xr = GetOpenXR();
		xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.25f + 0.55f * pullRatio, 0.09f);
		xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.08f + 0.25f * pullRatio, 0.05f);
	}

	void SpawnTarget() {
		if (!rangeCreated_) CreateShootingRange();
		if (!rangeCreated_) return;
		const size_t targetId = nextTargetId_++, laneIndex = targetId % rangeLanes_.size() ? 0 : 0;
		(void)laneIndex;
		const size_t laneIdx = (targetId - 1) % rangeLanes_.size();
		(void)laneIdx;
		const size_t laneI = nextTargetId_ - 1;
		(void)laneI;
		const size_t realLane = (targetId - 1) % rangeLanes_.size();
		(void)realLane;
		const auto& lane = rangeLanes_[(targetId - 1) % rangeLanes_.size()];
		const size_t laneIdx2 = (targetId - 1) % rangeLanes_.size();
		const bool fromLeft = (laneIdx2 % 2) == 0;
		const float direction = fromLeft ? 1.0f : -1.0f;
		const float entryX = rangeCenter_.x - direction * rangeBoxCenterOffset_, exitX = rangeCenter_.x + direction * rangeBoxCenterOffset_;
		const glm::vec3 pos(entryX, lane.targetY, lane.z), railPoint(entryX, lane.railY, lane.z);
		const float middleRadius = targetRadius_ * (2.0f / 3.0f), innerRadius = targetRadius_ * (1.0f / 3.0f);
		const glm::vec3 red{0.95f, 0.25f, 0.2f}, white{1.0f, 1.0f, 1.0f};
		auto target = AddMeshObject(("Target" + std::to_string(targetId)).c_str(), MakeTargetRegionMesh(middleRadius, targetRadius_, true), white, pos);
		target->PushMesh(MakeTargetRegionMesh(innerRadius, middleRadius, false));
		target->PushMesh(MakeTargetRegionMesh(0.0f, innerRadius, false));
		const glm::vec3 regionColors[3] = {red, white, red};
		for (size_t i = 0; i < 3; ++i) {
			target->meshes[i]->SetColor(glm::vec4(regionColors[i], 1.0f));
			target->meshes[i]->loadTexture(MakeSolidColorImage(regionColors[i]), fe::TextureScaling::Nearest);
		}
		auto rod = AddCube("TargetRod", {0.30f, 0.18f, 0.08f}, 1.0f, (pos + railPoint) * 0.5f);
		auto hanger = AddCube("TargetHanger", {0.16f, 0.18f, 0.20f}, 1.0f, railPoint);
		hanger->SetScale(glm::vec3(0.24f, 0.12f, 0.24f));
		SetSegment(rod.get(), railPoint, pos + glm::vec3(0.0f, targetRadius_, 0.0f), 0.05f);

		TargetState state;
		state.object = target;
		state.id = targetId;
		state.zones[0] = {TargetZone::OuterRing, middleRadius, targetRadius_, 0};
		state.zones[1] = {TargetZone::MiddleRing, innerRadius, middleRadius, 1};
		state.zones[2] = {TargetZone::InnerCircle, 0.0f, innerRadius, 2};
		state.prevPos = pos;
		state.prevOrientation = target->state.orientation;
		state.velocity = glm::vec3(direction * targetRailSpeed_, 0.0f, 0.0f);
		state.attachedToRod = true;

		RangeCarriage carriage;
		carriage.rod = rod;
		carriage.hanger = hanger;
		carriage.id = targetId;
		carriage.lane = (targetId - 1) % rangeLanes_.size();
		carriage.x = entryX;
		carriage.railY = lane.railY;
		carriage.targetY = lane.targetY;
		carriage.z = lane.z;
		carriage.direction = direction;
		carriage.exitX = exitX;
		rangeCarriages_.push_back(std::move(carriage));
		targets_.push_back(std::move(state));
	}

	void UpdateRangeCarriages(float dt) {
		for (auto& carriage : rangeCarriages_) {
			if (!carriage.active) continue;
			carriage.x += carriage.direction * targetRailSpeed_ * dt;
			const glm::vec3 railPoint(carriage.x, carriage.railY, carriage.z);
			if (carriage.hanger) carriage.hanger->SetPosition(railPoint);
			if (carriage.rod) {
				glm::vec3 rodBottom(carriage.x, carriage.targetY + targetRadius_, carriage.z);
				if (auto* target = FindTarget(carriage.id); target && target->attachedToRod) {
					target->object->SetPosition({carriage.x, carriage.targetY, carriage.z});
					rodBottom = target->object->state.position + glm::vec3(0.0f, targetRadius_, 0.0f);
				}
				carriage.rod->visible = true;
				SetSegment(carriage.rod.get(), railPoint, rodBottom, 0.05f);
			}
			const bool reachedExit = carriage.direction > 0.0f ? carriage.x >= carriage.exitX - 0.25f : carriage.x <= carriage.exitX + 0.25f;
			if (!reachedExit) continue;
			carriage.active = false;
			if (carriage.rod) carriage.rod->visible = false;
			if (carriage.hanger) carriage.hanger->visible = false;
			if (auto* target = FindTarget(carriage.id); target && target->attachedToRod) {
				target->fading = true;
				target->fadeRemaining = 0.0f;
				target->alpha = 0.0f;
				target->object->visible = false;
			}
		}
	}

	void UpdateProjectilesAndTargets(float dt) {
		dt = std::max(0.0f, dt);
		targetSpawnTimer_ -= dt;
		if (targetSpawnTimer_ <= 0.0f) { SpawnTarget(); targetSpawnTimer_ = 1.2f; }
		const glm::vec3 gravity(0.0f, -gravityStrength_, 0.0f);

		for (auto& target : targets_) {
			if (!target.object) continue;
			target.prevPos = target.object->state.position;
			target.prevOrientation = target.object->state.orientation;
			if (target.attachedToRod) {
				target.object->SetPosition(target.prevPos + target.velocity * dt);
			} else {
				target.velocity += gravity * dt;
				if (target.fading) StepFade(target, dt);
				target.object->SetPosition(target.prevPos + target.velocity * dt);
				target.object->SetOrientation(IntegrateOrientation(target.prevOrientation, target.angularVelocity, dt));
			}
			SetObjectAlpha(*target.object, target.alpha);
		}
		UpdateRangeCarriages(dt);

		for (auto& arrow : arrows_) {
			if (!arrow.object) continue;
			if (arrow.stuck) {
				TargetState* target = FindTarget(arrow.targetId);
				if (!target || (target->fading && target->fadeRemaining <= 0.0f)) {
					arrow.stuck = false;
					arrow.targetId = 0;
					arrow.fading = true;
					arrow.fadeRemaining = 0.0f;
					arrow.alpha = 0.0f;
					SetObjectAlpha(*arrow.object, 0.0f);
					continue;
				}
				arrow.object->SetPosition(target->object->state.position + target->object->state.orientation * arrow.attachmentLocalPos);
				arrow.object->SetOrientation(target->object->state.orientation * arrow.attachmentLocalOrientation);
				StepFade(arrow, dt);
				arrow.prevPos = arrow.object->state.position;
				arrow.prevOrientation = arrow.object->state.orientation;
				SetObjectAlpha(*arrow.object, arrow.alpha);
				continue;
			}

			arrow.prevPos = arrow.object->state.position;
			arrow.prevOrientation = arrow.object->state.orientation;
			if (!arrow.fading) {
				arrow.life -= dt;
				if (arrow.life <= 0.0f) BeginFade(arrow);
			}
			arrow.velocity += gravity * dt;
			arrow.object->SetPosition(arrow.prevPos + arrow.velocity * dt);
			const float speed = glm::length(arrow.velocity);
			if (speed > 0.05f) arrow.object->SetOrientation(RotationFromTo(glm::vec3(0.0f, 0.0f, 1.0f), arrow.velocity / speed));
			if (arrow.fading) StepFade(arrow, dt);
			SetObjectAlpha(*arrow.object, arrow.alpha);
		}

		for (auto& arrow : arrows_) {
			if (!arrow.object || arrow.stuck || (arrow.fading && arrow.fadeRemaining <= 0.0f)) continue;
			TargetState* bestTarget = nullptr;
			float bestT = 1.1f;
			glm::vec3 bestLocal(0.0f);
			for (auto& target : targets_) {
				if (!target.object || (target.fading && target.fadeRemaining <= 0.0f)) continue;
				float hitT = 0.0f;
				glm::vec3 hitLocal(0.0f);
				if (SweepArrowTarget(arrow, target, hitT, hitLocal) && hitT < bestT) { bestT = hitT; bestTarget = &target; bestLocal = hitLocal; }
			}
			if (bestTarget) AttachArrow(arrow, *bestTarget, bestLocal);
		}

		const glm::vec3 playerCenter = player ? player->state.position : glm::vec3(0.0f);
		Prune(arrows_, [&](ArrowShot& a) {
			if (!a.object || (a.fading && a.fadeRemaining <= 0.0f)) return true;
			if (glm::length(a.object->state.position - playerCenter) > 60.0f) BeginFade(a);
			return false;
		}, [&](ArrowShot& a) { if (a.object) scene->RemoveObject(a.object); });

		Prune(targets_, [&](TargetState& t) {
			const bool dead = !t.object || (t.fading && t.fadeRemaining <= 0.0f);
			if (!dead && (std::abs(t.object->state.position.x - rangeCenter_.x) > 10.0f || t.object->state.position.y < -5.0f)) {
				t.fading = true;
				if (t.fadeRemaining <= 0.0f) t.fadeRemaining = fadeDuration_;
			}
			return dead;
		}, [&](TargetState& t) { if (t.object) scene->RemoveObject(t.object); });

		Prune(rangeCarriages_, [](const RangeCarriage& c) { return !c.active; }, [&](RangeCarriage& c) {
			if (c.rod) scene->RemoveObject(c.rod);
			if (c.hanger) scene->RemoveObject(c.hanger);
		});
	}

	void GrabObject(const std::shared_ptr<fe::Object>& object, int handIndex, const glm::vec3& handPos, const glm::quat& handRot) {
		if (!object) return;
		const glm::quat inverse = glm::inverse(handRot);
		grabbed_ = object;
		grabbedHand_ = handIndex;
		grabOffset_ = inverse * (object->state.position - handPos);
		grabRotation_ = inverse * object->state.orientation;
		grabWasStatic_ = object->isStatic;
		object->isStatic = true;
		GetOpenXR().TriggerHaptic(XRHand(static_cast<size_t>(handIndex)), 0.8f, 0.1f);
	}

	void ReleaseGrabbedObject() {
		if (!grabbed_) return;
		if (grabbed_->physicsObject) {
			grabbed_->physicsObject->SetPosition(grabbed_->state.position);
			grabbed_->physicsObject->SetRotation(grabbed_->state.orientation);
			const size_t i = static_cast<size_t>(grabbedHand_);
			glm::vec3 throwVelocity = hands_[i].velocity * 2.5f, spin = hands_[i].angularVelocity;
			const float speed = glm::length(throwVelocity), spinLength = glm::length(spin);
			if (speed > 45.0f) throwVelocity = throwVelocity / speed * 45.0f;
			if (spinLength > 30.0f) spin = spin / spinLength * 30.0f;
			grabbed_->physicsObject->SetLinearVelocity(throwVelocity);
			grabbed_->physicsObject->SetAngularVelocity(spin);
		}
		grabbed_->isStatic = grabWasStatic_;
		grabbed_.reset();
		grabbedHand_ = -1;
	}

	void CreatePlayer() {
		player = std::make_shared<fe::Character>();
		scene->AddObject(player);
		player->state.position = playerSpawn;
		player->gravityEnabled = true;
		player->moveSpeed = walkSpeed;
		if (auto* physics = GetPhysicsFactory()) {
			if (auto body = physics->CreateCharacter(playerHeight, 0.30f, player->state.position, false)) {
				player->SetPhysicsCharacter(std::move(body));
				player->physicsCharacter->SetPosition(player->state.position);
				player->physicsCharacter->SetJumpSpeed(player->jumpSpeed);
			}
		}
		ApplyVREyeHeight();
		SyncCameraToPlayer();
	}

	void ApplyVREyeHeight() {
		const float centerOffset = player && player->physicsCharacter ? player->physicsCharacter->GetCenterOffset() : playerHeight * 0.5f;
		positionOffset.y = playerHeight - centerOffset;
	}

	void WalkingUpdate(fe::SDLWindow* window) {
		if (!player) return;
		player->moveSpeed = window->IsKeyDown(SDL_SCANCODE_LCTRL) ? sprintSpeed : walkSpeed;
		const std::pair<SDL_Scancode, fe::Direction> moves[] = {
			{SDL_SCANCODE_W, fe::Direction::Forwards}, {SDL_SCANCODE_S, fe::Direction::Backwards},
			{SDL_SCANCODE_A, fe::Direction::Left}, {SDL_SCANCODE_D, fe::Direction::Right}};
		for (const auto& move : moves) if (window->IsKeyDown(move.first)) player->Move(move.second, camera.get());
	}

	void SyncCameraToPlayer() {
		if (!player) return;
		const float height = player->physicsCharacter ? player->physicsCharacter->GetHeight() : 1.5f;
		camera->SetPos(player->state.position + glm::vec3(0.0f, 0.4f * height, 0.0f));
	}

	void RespawnIfFell() {
		if (!player || !player->physicsCharacter) return;
		glm::vec3 position = player->physicsCharacter->GetPosition();
		if (position.y >= -5.0f) return;
		const int surface = chunkManager->GetSurfaceHeight(static_cast<int>(std::floor(position.x)), static_cast<int>(std::floor(position.z)));
		if (surface <= 0) return;
		position.y = static_cast<float>(surface) + 1.2f;
		player->physicsCharacter->SetPosition(position);
		player->physicsCharacter->SetLinearVelocity(glm::vec3(0.0f));
		player->state.position = position;
	}

	void OnDraw() override {
		fe::EditableGame::OnDraw();
#ifdef FE_HAS_VULKAN
		if (chunkBatcher_ && useVulkan) { chunkBatcher_->Update(camera->GetPos()); chunkBatcher_->Draw(); }
#endif
	}

	// NEW: redirect the 3D scene into an offscreen color+depth target before clear()/RenderScene().
	void OnBeforeScene() override {
		return; // shockwave disabled
		if (useVulkan || !renderDevice) return;
		auto* window = getWindow<fe::SDLWindow>();
		if (!window) return;
		window->MakeCurrentGLContext();
		const fe::WindowSize fb = window->GetFramebufferSize();
		if (fb.width <= 0 || fb.height <= 0) return;
		EnsureShockwaveTarget(fb.width, fb.height);
		if (!shockwaveFramebuffer_) return;
		glGetIntegerv(GL_FRAMEBUFFER_BINDING, &shockwaveSavedFbo_);
		glGetIntegerv(GL_VIEWPORT, shockwaveSavedViewport_);
		renderDevice->Resize(fb.width, fb.height);
		// OpenGLRenderDevice::CreateFramebuffer packs the GL FBO name in the low 32 bits.
		renderDevice->BindFramebuffer(static_cast<int>(shockwaveFramebuffer_ & 0xFFFFFFFFULL));
		shockwaveBound_ = true;
	}

	// NEW: draw the fullscreen shockwave triangle after the scene and before drawUI().
	void OnAfterScene() override {
		return; // shockwave disabled
		RestoreShockwaveFramebuffer();
		if (useVulkan || !renderDevice || !camera || !shockwaveFramebuffer_ || !shockwaveShader_ || !shockwaveShader_->IsLinked()) return;
		auto* window = getWindow<fe::SDLWindow>();
		if (!window) return;
		const fe::WindowSize fb = window->GetFramebufferSize();
		if (fb.width <= 0 || fb.height <= 0) return;

		const double now = fpsCounter.getTime();
		constexpr float waveLifetime = 4.0f;
		size_t alive = 0;
		for (size_t i = 0; i < shockwaveCount_; ++i) {
			const float age = static_cast<float>(now - shockwaves_[i].startTime);
			if (age < 0.0f || age > waveLifetime) continue;
			shockwaves_[alive++] = shockwaves_[i];
		}
		shockwaveCount_ = alive;

		float waveData[maxShockwaves_ * 4] = {};
		int activeCount = 0;
		const glm::mat4 viewProj = camera->GetProjectionMatrix() * camera->GetViewMatrix();
		for (size_t i = 0; i < shockwaveCount_; ++i) {
			const glm::vec4 clip = viewProj * glm::vec4(shockwaves_[i].worldPos, 1.0f);
			if (clip.w <= 0.0f) continue;
			const glm::vec3 ndc = glm::vec3(clip) / clip.w;
			waveData[activeCount * 4 + 0] = ndc.x * 0.5f + 0.5f;
			waveData[activeCount * 4 + 1] = ndc.y * 0.5f + 0.5f;
			waveData[activeCount * 4 + 2] = static_cast<float>(now - shockwaves_[i].startTime);
			waveData[activeCount * 4 + 3] = 1.0f;
			++activeCount;
		}

		GLboolean depthTest = glIsEnabled(GL_DEPTH_TEST);
		GLboolean cullFace = glIsEnabled(GL_CULL_FACE);
		GLboolean blend = glIsEnabled(GL_BLEND);
		GLint prevProgram = 0, prevVao = 0, prevActiveTexture = 0, prevTexture = 0;
		glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
		glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
		glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTexture);
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTexture);

		glDisable(GL_DEPTH_TEST);
		glDisable(GL_CULL_FACE);
		glDisable(GL_BLEND);
		shockwaveShader_->Use();
		const GLuint program = shockwaveShader_->getId();
		glUniform1i(glGetUniformLocation(program, "sceneTexture"), 0);
		glUniform1f(glGetUniformLocation(program, "aspect"), static_cast<float>(fb.width) / static_cast<float>(fb.height));
		glUniform1i(glGetUniformLocation(program, "waveCount"), activeCount);
		glUniform4fv(glGetUniformLocation(program, "waves"), static_cast<GLsizei>(maxShockwaves_), waveData);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(shockwaveColorTexture_));
		glBindVertexArray(shockwaveVao_);
		glDrawArrays(GL_TRIANGLES, 0, 3);

		glBindVertexArray(prevVao);
		glBindTexture(GL_TEXTURE_2D, prevTexture);
		glActiveTexture(static_cast<GLenum>(prevActiveTexture));
		glUseProgram(static_cast<GLuint>(prevProgram));
		if (depthTest) glEnable(GL_DEPTH_TEST);
		if (cullFace) glEnable(GL_CULL_FACE);
		if (blend) glEnable(GL_BLEND);
	}

	void ProcessInput() {
		SDL_Event event;
		auto* window = getWindow<fe::SDLWindow>();
		auto look = [&](float dx, float dy, float sensitivity) {
			camera->yaw += dx * sensitivity;
			camera->pitch = std::clamp(camera->pitch - dy * sensitivity, -89.0f, 89.0f);
			camera->UpdateDirection();
		};
		while (window->PollSDLEvent(&event)) {
			ImGui_ImplSDL3_ProcessEvent(&event);
			const bool uiCaptures = ImGui::GetIO().WantCaptureMouse;
			const bool xrRunning = GetOpenXR().IsSessionRunning();
			if (xrRunning && screenChargeActive_) CancelScreenCharge();
			switch (event.type) {
			case SDL_EVENT_QUIT: window->PrepareClose(); break;
			case SDL_EVENT_MOUSE_BUTTON_DOWN:
				if (!xrRunning && event.button.which != SDL_TOUCH_MOUSEID && event.button.button == SDL_BUTTON_LEFT && !uiCaptures) {
					mouseDragActive_ = true;
					if (!window->IsCapturingMouse()) window->StartMouseCapture();
					if (!touchActive_) BeginScreenCharge(false);
				}
				break;
			case SDL_EVENT_MOUSE_BUTTON_UP:
				if (!xrRunning && event.button.which != SDL_TOUCH_MOUSEID && event.button.button == SDL_BUTTON_LEFT && !uiCaptures) {
					mouseDragActive_ = false;
					if (screenChargeActive_ && !screenChargeTouch_) ReleaseScreenCharge();
				}
				break;
			case SDL_EVENT_WINDOW_RESIZED:
			case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
				ResizeShockwaveTarget();
				Redraw();
				break;
			case SDL_EVENT_MOUSE_MOTION:
				if (!xrRunning && event.motion.which != SDL_TOUCH_MOUSEID && window->IsCapturingMouse() && !uiCaptures)
					look(static_cast<float>(event.motion.xrel), static_cast<float>(event.motion.yrel), 0.1f);
				break;
			case SDL_EVENT_FINGER_DOWN:
				if (event.tfinger.touchID == SDL_MOUSE_TOUCHID)
					break;
				if (!xrRunning && !uiCaptures && !touchActive_) {
					touchActive_ = true;
					touchFingerId_ = event.tfinger.fingerID;
					BeginScreenCharge(true);
				}
				break;
			case SDL_EVENT_FINGER_MOTION:
				if (event.tfinger.touchID == SDL_MOUSE_TOUCHID)
					break;
				if (!xrRunning && touchActive_ && event.tfinger.fingerID == touchFingerId_)
					look(event.tfinger.dx * window->width, event.tfinger.dy * window->height, 0.18f);
				break;
			case SDL_EVENT_FINGER_UP:
			case SDL_EVENT_FINGER_CANCELED:
				if (event.tfinger.touchID == SDL_MOUSE_TOUCHID)
					break;
				if (touchActive_ && event.tfinger.fingerID == touchFingerId_) {
					touchActive_ = false;
					if (!xrRunning && event.type == SDL_EVENT_FINGER_UP && !uiCaptures && screenChargeActive_) ReleaseScreenCharge();
					else CancelScreenCharge();
				}
				break;
			case SDL_EVENT_WINDOW_FOCUS_LOST:
				mouseDragActive_ = false;
				touchActive_ = false;
				CancelScreenCharge();
				break;
			case SDL_EVENT_KEY_DOWN:
				switch (event.key.key) {
				case SDLK_F11: window->ToggleFullscreen(); break;
				case SDLK_F3: ToggleDebugUI(); break;
				case SDLK_F2: window->StartMouseCapture(); break;
				case SDLK_F4: ToggleXR(); break;
				default: break;
				}
				break;
			default: break;
			}
		}
		if (window->IsKeyDown(SDL_SCANCODE_ESCAPE) || ImGui::GetIO().WantCaptureMouse) {
			mouseDragActive_ = false;
			CancelScreenCharge();
			window->StopMouseCapture();
		}
	}

	void initUI() override {}
	void ToggleDebugUI() override { fe::XRGame::ToggleDebugUI(); }
	bool IsDebugUIVisible() const override { return fe::XRGame::IsDebugUIVisible(); }

	void drawUI() override {
		const bool showXR = IsInstanceValid();
		const bool hasHandModel = (handModels_[0] && handModels_[0]->IsLoaded()) || (handModels_[1] && handModels_[1]->IsLoaded());
		const bool screenMode = !GetOpenXR().IsSessionRunning();
		if (!showDebugUI && !showXR && !hasHandModel && !screenMode) return;
		BeginFrame();
		if (screenMode) DrawScreenHUD();
		if (showXR) DrawXRUI();
		if (showDebugUI) DrawDebugUI();
		EndFrame();
	}

	void DrawScreenHUD() {
		const ImVec2 displaySize = ImGui::GetIO().DisplaySize;
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(displaySize);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		ImGui::Begin("ScreenHUD", nullptr,
			ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
			ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings);
		const ImVec2 center(displaySize.x * 0.5f, displaySize.y * 0.5f);
		auto* drawList = ImGui::GetWindowDrawList();
		drawList->AddCircle(center, 3.0f, IM_COL32(255, 255, 255, 190), 12, 1.5f);
		if (screenChargeActive_) {
			const float ratio = std::clamp(screenChargeTime_ / screenChargeDuration_, 0.0f, 1.0f);
			constexpr float pi = 3.14159265359f;
			constexpr int segments = 32;
			const int litSegments = static_cast<int>(std::round(ratio * segments));
			const float radius = 18.0f;
			const ImU32 color = IM_COL32(255, static_cast<int>(160.0f + 80.0f * ratio), 80, 230);
			for (int i = 0; i < litSegments; ++i) {
				const float a0 = -0.5f * pi + 2.0f * pi * static_cast<float>(i) / segments;
				const float a1 = -0.5f * pi + 2.0f * pi * static_cast<float>(i + 1) / segments;
				drawList->AddLine(ImVec2(center.x + std::cos(a0) * radius, center.y + std::sin(a0) * radius),
					ImVec2(center.x + std::cos(a1) * radius, center.y + std::sin(a1) * radius), color, 3.0f);
			}
		}
		ImGui::End();
		ImGui::PopStyleVar();
	}

	void DrawXRUI() {
		const auto input = GetWorldInputState();
		auto& xr = GetOpenXR();
		ImGui::Begin("XR Controllers");
		const char* poseNames[4] = {"Left grip", "Left aim", "Right grip", "Right aim"};
		const glm::vec3 positions[4] = {input.leftGripPosition, input.leftAimPosition, input.rightGripPosition, input.rightAimPosition};
		const glm::quat rotations[4] = {input.leftGripOrientation, input.leftAimOrientation, input.rightGripOrientation, input.rightAimOrientation};
		const bool active[4] = {input.leftGripPoseActive, input.leftAimPoseActive, input.rightGripPoseActive, input.rightAimPoseActive};
		for (size_t i = 0; i < 4; ++i) {
			if (active[i]) ImGui::Text("%s  x %.3f  y %.3f  z %.3f", poseNames[i], positions[i].x, positions[i].y, positions[i].z);
			else ImGui::TextDisabled("%s  (not tracked)", poseNames[i]);
		}
		ImGui::Separator();
		for (size_t i = 0; i < 4; ++i)
			if (active[i]) ImGui::Text("%s rot  %.2f %.2f %.2f %.2f", poseNames[i], rotations[i].x, rotations[i].y, rotations[i].z, rotations[i].w);
		ImGui::Separator();
		ImGui::Text("Buttons");
		const char* buttonNames[8] = {"X (left, spawn)", "Y (left)", "A (right)", "B (right)", "Left trigger", "Right trigger", "Left squeeze", "Right squeeze"};
		const bool buttons[8] = {
			xr.IsButtonHeld(fe::xr::OpenXR::Button::X), xr.IsButtonHeld(fe::xr::OpenXR::Button::Y),
			xr.IsButtonHeld(fe::xr::OpenXR::Button::A), xr.IsButtonHeld(fe::xr::OpenXR::Button::B),
			xr.IsButtonHeld(fe::xr::OpenXR::Button::LeftTrigger), xr.IsButtonHeld(fe::xr::OpenXR::Button::RightTrigger),
			xr.IsGripPressed(fe::xr::OpenXR::Hand::Left), xr.IsGripPressed(fe::xr::OpenXR::Hand::Right)};
		for (size_t i = 0; i < 8; ++i) {
			if (buttons[i]) ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "%s: DOWN", buttonNames[i]);
			else ImGui::TextDisabled("%s: up", buttonNames[i]);
		}
		ImGui::Text("Holding: %s (%s)", grabbed_ ? grabbed_->name.c_str() : "none", grabbedHand_ < 0 ? "-" : (grabbedHand_ == 0 ? "left" : "right"));
		ImGui::Text("Bow pull: %.2f / %.2f %s", bowPull_, bowMaxPull_, bowGrabbed_ ? "(grabbed)" : "");
		ImGui::Text("R pose grip:%d aim:%d  grip:%d trigger:%d", input.rightGripPoseActive ? 1 : 0, input.rightAimPoseActive ? 1 : 0,
			xr.IsGripPressed(fe::xr::OpenXR::Hand::Right) ? 1 : 0, xr.IsButtonHeld(fe::xr::OpenXR::Button::RightTrigger) ? 1 : 0);
		ImGui::Text("Targets: %zu  Arrows: %zu", targets_.size(), arrows_.size());
		ImGui::End();
	}

	void DrawDebugUI() {
		fe::EditableGame::DrawDebugUI();
		ImGui::Begin("SuperFlight");
		ImGui::Text("Gun inspection test fire: H = Desert Eagle slide");
		if (ImGui::CollapsingHeader("Terrain")) {
			ImGui::DragInt("Render Distance", &chunkLoadDistance);
			ImGui::DragInt("Physics Distance", &physicsDistance, 0.5f, 0, 20);
			ImGui::SliderInt("Terrain Pre-gen", &chunkOutgenDistance, 1, 10);
		}
		if (ImGui::CollapsingHeader("Player")) {
			ImGui::SliderFloat("VR Eye Height", &playerHeight, 1.0f, 2.2f, "%.2f m");
			ImGui::Text("VR origin offset: %.2f m", positionOffset.y);
		}
		if (ImGui::CollapsingHeader("Tunnel")) {
			if (ImGui::Checkbox("Enabled", &tunnelEnabled_)) {
				if (tunnelEnabled_) CreateTunnel();
				else if (tunnel_) tunnel_->Despawn();
			}
			bool rebuild = ImGui::SliderFloat("Radius", &tunnelRadius_, 2.0f, 30.0f);
			rebuild |= ImGui::SliderInt("Chunks", &tunnelSegments_, 2, 16);
			if (ImGui::SliderFloat("Flow Speed", &tunnelFlowSpeed_, 0.0f, 40.0f) && tunnel_) tunnel_->GetSettings().flowSpeed = tunnelFlowSpeed_;
			if (rebuild) RebuildTunnel();
			if (tunnel_ && tunnel_->IsSpawned()) ImGui::Text("Chunks live: %d  time: %.1fs", tunnel_->GetChunkCount(), tunnel_->GetElapsedTime());
		}
		ImGui::End();
	}

private:
	// NEW: inline post-process shader matching the engine's GL330 / GLES300 conventions.
	void InitShockwavePostProcess() {
		return; // shockwave disabled
		if (shockwaveShader_) return;
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
		const std::string header = "#version 300 es\nprecision highp float;\nprecision highp sampler2D;\n";
#else
		const std::string header = "#version 330 core\n";
#endif
		const std::string vertexSource = header + R"(
out vec2 vUv;
void main()
{
    vec2 p = vec2(gl_VertexID == 1 ? 2.0 : 0.0, gl_VertexID == 2 ? 2.0 : 0.0);
    vUv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
		const std::string fragmentSource = header + R"(
in vec2 vUv;
out vec4 FragColor;
uniform sampler2D sceneTexture;
uniform float aspect;
uniform int waveCount;
uniform vec4 waves[8];

void main()
{
    vec2 uv = vUv;
    vec2 offset = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        if (i >= waveCount) break;
        vec2 d = uv - waves[i].xy;
        d.x *= aspect;
        float dist = length(d);
        float age = waves[i].z;
        float x = dist - age * 0.5;
        float wave = sin(x * 60.0) * exp(-x * x * 200.0) * exp(-age * 2.0);
        vec2 waveOffset = dist > 1e-6 ? (d / dist) * (wave * 0.03) : vec2(0.0);
        waveOffset.x /= aspect;
        offset += waveOffset;
    }
    FragColor = texture(sceneTexture, clamp(uv + offset, 0.0, 1.0));
}
)";
		shockwaveShader_ = std::make_unique<fe::ShaderProgram>();
		bool ok = false;
		try {
			ok = shockwaveShader_->LoadShaderTexts(vertexSource, fragmentSource);
		} catch (const std::exception& e) {
			fe::LogWarning("[SuperShot] Shockwave shader link failed: %s", e.what());
		}
		if (!ok) {
			fe::LogWarning("[SuperShot] Shockwave shader failed to compile");
			shockwaveShader_.reset();
			return;
		}
		glGenVertexArrays(1, &shockwaveVao_);
	}

	void ReleaseShockwaveTarget() {
		if (renderDevice && shockwaveFramebuffer_) renderDevice->DestroyFramebuffer(shockwaveFramebuffer_);
		if (renderDevice && shockwaveColorTexture_) renderDevice->DestroyColorAttachment(shockwaveColorTexture_);
		shockwaveFramebuffer_ = 0;
		shockwaveColorTexture_ = 0;
		shockwaveWidth_ = 0;
		shockwaveHeight_ = 0;
	}

	void EnsureShockwaveTarget(int width, int height) {
		(void)width; (void)height;
		return; // shockwave disabled
		if (useVulkan || !renderDevice || width <= 0 || height <= 0) return;
		if (!shockwaveShader_) InitShockwavePostProcess();
		if (!shockwaveShader_) return;
		if (shockwaveFramebuffer_ && width == shockwaveWidth_ && height == shockwaveHeight_) return;
		ReleaseShockwaveTarget();
		shockwaveColorTexture_ = renderDevice->CreateColorAttachment(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
		if (!shockwaveColorTexture_) return;
		glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(shockwaveColorTexture_));
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glBindTexture(GL_TEXTURE_2D, 0);
		shockwaveFramebuffer_ = renderDevice->CreateFramebuffer(shockwaveColorTexture_,
			static_cast<uint32_t>(width), static_cast<uint32_t>(height), 0, GL_DEPTH_COMPONENT24);
		shockwaveWidth_ = width;
		shockwaveHeight_ = height;
	}

	void ResizeShockwaveTarget() {
		return; // shockwave disabled
		if (useVulkan || !renderDevice) return;
		auto* window = getWindow<fe::SDLWindow>();
		if (!window) return;
		const fe::WindowSize fb = window->GetFramebufferSize();
		if (fb.width <= 0 || fb.height <= 0) return;
		ReleaseShockwaveTarget();
		EnsureShockwaveTarget(fb.width, fb.height);
	}

	void RestoreShockwaveFramebuffer() {
		if (!shockwaveBound_) return;
		if (renderDevice) renderDevice->BindFramebuffer(shockwaveSavedFbo_);
		glViewport(shockwaveSavedViewport_[0], shockwaveSavedViewport_[1], shockwaveSavedViewport_[2], shockwaveSavedViewport_[3]);
		shockwaveBound_ = false;
	}

	void InitSoundEffects() {
		if (audio_.loadFile("bow_draw", "Sounds/bow_draw.mp3")) audio_.setLooping("bow_draw", false);
		audio_.loadFile("bow_release", "Sounds/bow_release.mp3");
		audio_.loadFile("arrow_impact", "Sounds/arrow_impact.mp3");
	}

	void StartBowDrawSound() {
		if (!bowDrawSoundPlaying_) bowDrawSoundPlaying_ = audio_.play("bow_draw", fe::Random::NextFloat(0.9f, 1.1f));
	}

	void StopBowDrawSound() {
		audio_.stop("bow_draw");
		bowDrawSoundPlaying_ = false;
	}

	fe::xr::OpenXR::InputState GetWorldInputState() const {
		const glm::vec3 origin = player ? player->state.position : glm::vec3(0.0f);
		return GetOpenXR().GetWorldInputState(origin + positionOffset, glm::angleAxis(playerYaw, glm::vec3(0.0f, 1.0f, 0.0f)));
	}

	std::unique_ptr<HandModel> handModels_[2];
	float handScale_ = 0.1f;
	glm::vec3 handPosition_{0.0f, 30.0f, 8.4f};
	bool desertTestKeyWasDown_ = false;

	const glm::vec3 playerSpawn{0.0f, 33.0f, 10.0f};
	float walkSpeed = 25.0f, sprintSpeed = 40.0f;

	std::unique_ptr<ChunkManager> chunkManager = std::make_unique<ChunkManager>(4);
	std::unique_ptr<fe::TunnelGenerator> tunnel_;
	bool tunnelEnabled_ = false;
	float tunnelRadius_ = 8.0f, tunnelFlowSpeed_ = 8.0f;
	int tunnelSegments_ = 4, chunkLoadDistance = 8, chunkOutgenDistance = 1, physicsDistance = 2;
#ifdef FE_HAS_VULKAN
	std::unique_ptr<ChunkBatcher> chunkBatcher_;
#endif

	HandRig hands_[2];
	std::vector<std::shared_ptr<fe::Object>> grabbable_;
	float ballRadius_ = 0.25f;
	std::shared_ptr<fe::Object> grabbed_;
	int grabbedHand_ = -1;
	glm::vec3 grabOffset_{0.0f};
	glm::quat grabRotation_{1.0f, 0.0f, 0.0f, 0.0f};
	bool grabWasStatic_ = false;

	std::array<InspectionGunRig, 2> inspectionGuns_{};
	float inspectionSlideDuration_ = 0.14f;

	fe::Audio audio_;
	bool bowDrawSoundPlaying_ = false, bowGrabbed_ = false, bowRightGripWasDown_ = false;
	std::shared_ptr<fe::Object> bowRod_, bowArrow_;
	fe::Object* bowGrip_ = nullptr;
	std::array<fe::Object*, 4> bowLimbParts_{};
	std::array<fe::Object*, 2> bowStringParts_{};
	float bowPull_ = 0.0f, bowGrabPullOffset_ = 0.0f, bowMaxPull_ = 0.35f, bowMinPullToFire_ = 0.06f;
	float bowGrabRadius_ = 0.30f, bowRodLength_ = 0.55f, bowHapticStep_ = 0.035f;
	int bowHapticLastStep_ = 0;

	bool screenChargeActive_ = false, screenChargeTouch_ = false, touchActive_ = false, mouseDragActive_ = false;
	SDL_FingerID touchFingerId_ = 0;
	float screenChargeTime_ = 0.0f, screenPull_ = 0.0f, screenChargeDuration_ = 0.85f;

	float arrowRadius_ = 0.006f, arrowLength_ = 0.55f, arrowMaxSpeed_ = 65.0f, arrowLifeSeconds_ = 8.0f;
	float fadeDuration_ = 1.5f, gravityStrength_ = 20.0f, arrowMass_ = 0.15f, targetMass_ = 1.0f, momentumTransfer_ = 0.85f;
	float targetRadius_ = 0.22f * 1.33f, targetThickness_ = 0.08f * 1.33f;
	size_t nextTargetId_ = 1;

	bool rangeCreated_ = false;
	float rangeGroundY_ = 0.0f;
	glm::vec3 rangeCenter_{0.0f};
	float floorMinX_ = 0.0f, floorMaxX_ = 0.0f, floorMinZ_ = 0.0f, floorMaxZ_ = 0.0f;
	static constexpr float rangeBoxCenterOffset_ = 7.5f * 0.70f, rangeBoxHalfWidth_ = 0.70f, targetLaneSpacing_ = 0.9f * 2.50f;
	std::array<RangeLane, 5> rangeLanes_{};
	std::vector<RangeCarriage> rangeCarriages_;
	float targetRailSpeed_ = 2.5f;

	std::vector<ArrowShot> arrows_;
	std::vector<TargetState> targets_;
	float targetSpawnTimer_ = 0.5f;

	std::shared_ptr<fe::Object> sky_;
	LocalClouds localClouds_;

	static constexpr size_t maxShockwaves_ = 8;
	std::array<Shockwave, maxShockwaves_> shockwaves_{};
	size_t shockwaveCount_ = 0;
	uint64_t shockwaveColorTexture_ = 0, shockwaveFramebuffer_ = 0;
	int shockwaveWidth_ = 0, shockwaveHeight_ = 0;
	GLint shockwaveSavedFbo_ = 0;
	GLint shockwaveSavedViewport_[4] = {0, 0, 0, 0};
	bool shockwaveBound_ = false;
	std::unique_ptr<fe::ShaderProgram> shockwaveShader_;
	GLuint shockwaveVao_ = 0;
};
