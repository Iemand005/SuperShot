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
#ifdef FE_HAS_VULKAN
#include "ChunkMesher.hpp"
#include "ChunkBatcher.hpp"
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

class SuperFlight : public fe::EditableGame
{
	struct ArrowShot;
	struct TargetState;

	enum class TargetZone
	{
		OuterRing,
		MiddleRing,
		InnerCircle
	};

	struct TargetZoneInfo
	{
		TargetZone zone;
		float innerRadius;
		float outerRadius;
		size_t meshIndex;
	};

public:
	explicit SuperFlight(fe::XRGameOptions options) : fe::EditableGame(options)
	{
		SetClearColor(0.05f, 0.07f, 0.12f);
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
		LoadShaders("resources/shaders/VertexShader_gles300.glsl",
			"resources/shaders/FragmentShader_gles300.glsl");
#else
		if (!options.useVulkan)
			LoadShaders("resources/shaders/VertexShader_gl330.glsl",
				"resources/shaders/FragmentShader_gl330.glsl");
#endif
#ifdef FE_HAS_VULKAN
		if (options.useVulkan)
		{
			LoadShaders<fe::VertexArray>("resources/shaders/VertexShader_vk_array.spv", "resources/shaders/FragmentShader_vk_array.spv");
			LoadShaders<VoxelPackedVertex>("resources/shaders/VertexShader_vk_foxcraft.spv", "resources/shaders/FragmentShader_vk_array.spv");
			chunkBatcher_ = std::make_unique<ChunkBatcher>(
				static_cast<fe::VulkanDevice *>(renderDevice.get()),
				ChunkMesher::BuildBlockTextureImages());
			chunkManager->SetBatcher(chunkBatcher_.get());
			chunkManager->SetUseBatcherPath(true);
		}
#endif
		// Lower default VR eye height so the player isn't too high off the ground.
		playerHeight = 1.2f;
		camera->SetPos(glm::vec3(0.0f, 70.0f, 0.0f));
		camera->LookAt(glm::vec3(0.0f, 70.0f, -10.0f));
	}

	void Init() override
	{
		auto *window = getWindow<fe::SDLWindow>();
		window->Show();
		window->DisableVSync();
		camera->SetAspect(window->width, window->height);
		SetupWorld();
		InitSoundEffects();
		LoadHandModel();
		// Grab the mouse for mouselook. Without this relative mouse mode never
		// engages on the web (pointer lock needs the grab), so mouselook dies.
		window->StartMouseCapture();
	}

	void Step() override
	{
		ProcessInput();
		const float dt = static_cast<float>(fpsCounter.deltaTime);
		auto *window = getWindow<fe::SDLWindow>();

		// Keyboard controls re-enabled: WASD moves the player (LeftCtrl sprint).
		// Mouse look is unaffected.
		WalkingUpdate(window, dt);

		const bool desertTestDown = window->IsKeyDown(SDL_SCANCODE_H);
		if (desertTestDown && !desertTestKeyWasDown_)
			TriggerInspectionGunSlide(1);
		desertTestKeyWasDown_ = desertTestDown;

		// Terrain is disabled: no chunks are streamed, so there is nothing
		// under the player and they float in the tunnel.
		Update();

		UpdateControllerCubes(dt);
		UpdateInspectionGunSlides(dt);
		UpdateProjectilesAndTargets(dt);

		RespawnIfFell();
		ApplyVREyeHeight();
		SyncCameraToPlayer();
		UpdateTunnel(dt);
		Redraw();
	}

	void UpdateXR(float dt) override
	{
		// Terrain is disabled; keep the player floating in the tunnel.
		UpdateControllerCubes(dt);
		UpdateInspectionGunSlides(dt);
		UpdateProjectilesAndTargets(dt);

		RespawnIfFell();
		ApplyVREyeHeight();
		UpdateTunnel(dt);
	}

	void SetupWorld()
	{
		if (auto *physics = GetPhysicsFactory())
			physics->SetGravity(glm::vec3(0.0f, -20.0f, 0.0f));

		CreatePlayer();
		CreateControllerCubes();
		CreateShootingRange();
		// Landing strip / throwing lane removed: the player floats in the
		// open tunnel instead of standing on a floor.
		if (tunnelEnabled_)
			CreateTunnel();
		CreateBow();
		CreateGunInspection();
	}

	// The tunnel is anchored to the player and streams past them: the camera
	// does not travel down the tube, the tube scrolls around the camera.
	glm::vec3 TunnelCenter() const
	{
		if (player)
			return player->state.position + glm::vec3(0.0f, 1.0f, 0.0f);
		return camera->GetPos();
	}

	static glm::quat TunnelOrientation()
	{
		// The generator seeds its path along +Z; the player faces -Z.
		return glm::angleAxis(glm::radians(180.0f), glm::vec3(0.0f, 1.0f, 0.0f));
	}

	void CreateTunnel()
	{
		if (!scene || (tunnel_ && tunnel_->IsSpawned()))
			return;

		tunnel_ = std::make_unique<fe::TunnelGenerator>();
		auto &settings = tunnel_->GetSettings();
		settings.radius = tunnelRadius_;
		settings.activeSegments = tunnelSegments_;
		settings.maxSegments = 16;
		settings.flowSpeed = tunnelFlowSpeed_;
		settings.followSpeed = 0.0f; // stay wrapped around the player
		settings.segmentLength = 18.0f;
		settings.tunnelSegments = 48;
		settings.subdivisionsPerSegment = 24;
		settings.insideOut = true;
		settings.color = glm::vec3(0.55f, 0.08f, 0.12f);

		const glm::vec3 center = TunnelCenter();
		tunnel_->Spawn(*scene, center);
		tunnel_->Update(center, TunnelOrientation(), 0.0f);
	}

	void RebuildTunnel()
	{
		if (tunnel_)
			tunnel_->Despawn();
		tunnel_.reset();
		if (tunnelEnabled_)
			CreateTunnel();
	}

	void UpdateTunnel(float dt)
	{
		if (!tunnelEnabled_)
		{
			if (tunnel_ && tunnel_->IsSpawned())
				tunnel_->Despawn();
			return;
		}
		if (!tunnel_ || !tunnel_->IsSpawned())
		{
			CreateTunnel();
			if (!tunnel_)
				return;
		}
		tunnel_->Update(TunnelCenter(), TunnelOrientation(), dt);
	}

	void LoadHandModel()
	{
		constexpr const char *handPath = "resources/Hand.glb";
		// Left hand is hidden: the bow occupies that hand.
		for (int i = 1; i < 2; ++i)
		{
			handModels_[i] = std::make_unique<HandModel>(handPath);
			if (!handModels_[i]->IsLoaded())
			{
				fe::LogToFile(std::string("Failed to load hand model: ") + handPath);
				handModels_[i].reset();
				continue;
			}
			scene->AddObject(handModels_[i]->GetRoot());
			fe::LogToFile(std::string("Loaded ") + (i == 0 ? "left" : "right") + " hand model: " + handModels_[i]->GetAnimationName()
				+ ", armature: " + handModels_[i]->GetArmatureName()
				+ ", bones: " + std::to_string(handModels_[i]->GetBoneNames().size()));
		}
		
		if (handModels_[1])
			handModels_[1]->SetPlacement(handPosition_, handScale_);
	}

	std::shared_ptr<fe::Object> AddCube(const char *name, glm::vec3 color, float size, glm::vec3 position)
	{
		auto object = std::make_shared<fe::Object>(fe::Primitives::GenerateCube(size));
		object->name = name;
		object->color = color;
		object->state.position = position;
		object->isStatic = true;
		scene->AddObject(object);
		return object;
	}

	std::shared_ptr<fe::Object> AddSolidBox(const char *name, glm::vec3 color, glm::vec3 size, glm::vec3 position)
	{
		auto object = AddCube(name, color, 1.0f, position);
		object->state.scale = size;
		if (auto *physics = GetPhysicsFactory())
		{
			auto body = physics->CreateObject(size, false, false);
			if (body)
			{
				body->SetPosition(position);
				object->SetPhysicsObject(std::move(body));
			}
		}
		return object;
	}


	std::shared_ptr<fe::Object> CreateBowl()
	{
		constexpr int segments = 24;
		constexpr float pi = 3.14159265359f;
		constexpr float outerBottom = 0.32f;
		constexpr float outerTop = 0.55f;
		constexpr float innerBottom = 0.28f;
		constexpr float innerTop = 0.50f;
		constexpr float height = 0.32f;
		constexpr float floorHeight = 0.05f;

		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;

		auto addRing = [&](float radius, float y, float radialSign, float up) {
			const unsigned int base = static_cast<unsigned int>(vertices.size());
			for (int i = 0; i < segments; ++i)
			{
				const float angle = 2.0f * pi * i / segments;
				const float c = std::cos(angle);
				const float s = std::sin(angle);
				const glm::vec3 normal = glm::normalize(glm::vec3(radialSign * c, up, radialSign * s));
				vertices.emplace_back(radius * c, y, radius * s,
					normal.x, normal.y, normal.z, static_cast<float>(i) / segments, y / height);
			}
			return base;
		};
		auto addCenter = [&](float y, float up) {
			const unsigned int index = static_cast<unsigned int>(vertices.size());
			vertices.emplace_back(0.0f, y, 0.0f, 0.0f, up, 0.0f, 0.5f, 0.5f);
			return index;
		};
		auto connect = [&](unsigned int lower, unsigned int upper, bool outward) {
			for (int i = 0; i < segments; ++i)
			{
				const unsigned int l0 = lower + i;
				const unsigned int l1 = lower + (i + 1) % segments;
				const unsigned int u0 = upper + i;
				const unsigned int u1 = upper + (i + 1) % segments;
				if (outward)
				{
					indices.push_back(l0); indices.push_back(u0); indices.push_back(l1);
					indices.push_back(l1); indices.push_back(u0); indices.push_back(u1);
				}
				else
				{
					indices.push_back(l0); indices.push_back(l1); indices.push_back(u0);
					indices.push_back(l1); indices.push_back(u1); indices.push_back(u0);
				}
			}
		};

		const unsigned int outerLower = addRing(outerBottom, 0.0f, 1.0f, 0.35f);
		const unsigned int outerUpper = addRing(outerTop, height, 1.0f, 0.35f);
		const unsigned int innerLower = addRing(innerBottom, floorHeight, -1.0f, 0.35f);
		const unsigned int innerUpper = addRing(innerTop, height, -1.0f, 0.35f);
		const unsigned int rimOuter = addRing(outerTop, height, 0.0f, 1.0f);
		const unsigned int rimInner = addRing(innerTop, height, 0.0f, 1.0f);
		const unsigned int floorRing = addRing(innerBottom, floorHeight, 0.0f, 1.0f);
		const unsigned int bottomRing = addRing(outerBottom, 0.0f, 0.0f, -1.0f);
		const unsigned int floorCenter = addCenter(floorHeight, 1.0f);
		const unsigned int bottomCenter = addCenter(0.0f, -1.0f);

		connect(outerLower, outerUpper, true);
		connect(innerLower, innerUpper, false);
		connect(rimOuter, rimInner, true);
		for (int i = 0; i < segments; ++i)
		{
			const unsigned int next = (i + 1) % segments;
			indices.push_back(floorCenter); indices.push_back(floorRing + next); indices.push_back(floorRing + i);
			indices.push_back(bottomCenter); indices.push_back(bottomRing + i); indices.push_back(bottomRing + next);
		}

		const std::vector<fe::Vertex> colliderVertices = vertices;
		const std::vector<unsigned int> colliderIndices = indices;

		auto bowl = std::make_shared<fe::Object>();
		bowl->name = "Bowl";
		bowl->isStatic = true;
		auto &mesh = bowl->EmplaceMesh<fe::Vertex>(std::move(vertices), std::move(indices));
		mesh.SetColor(glm::vec4(0.72f, 0.84f, 0.92f, 1.0f));
		bowl->color = glm::vec3(0.72f, 0.84f, 0.92f);

		if (auto *physics = GetPhysicsFactory())
		{
			if (auto body = physics->CreateObject(colliderVertices, colliderIndices))
				bowl->SetPhysicsObject(std::move(body));
		}
		return bowl;
	}

	void CreateControllerCubes()
	{
		const auto input = GetWorldInputState();
		const char *names[2] = {"LeftController", "RightController"};
		const glm::vec3 colors[2] = {{0.2f, 0.8f, 1.0f}, {1.0f, 0.5f, 0.1f}};
		const glm::vec3 offsets[2] = {{-0.25f, 1.2f, -0.3f}, {0.25f, 1.2f, -0.3f}};
		const bool active[2] = {input.leftGripPoseActive, input.rightGripPoseActive};
		for (size_t i = 0; i < 2; ++i)
		{
			hands_[i].cube = AddCube(names[i], colors[i], 0.08f, playerSpawn + offsets[i]);
			hands_[i].cube->visible = (i == 1) && active[i]; // left hand hidden (bow)
		}
	}

	std::shared_ptr<fe::Object> AddMeshObject(const char* name, fe::Mesh<> mesh,
		glm::vec3 color, glm::vec3 position)
	{
		auto object = std::make_shared<fe::Object>(std::move(mesh));
		object->name = name;
		object->color = color;
		object->state.position = position;
		object->isStatic = true;
		if (!object->meshes.empty())
			object->meshes[0]->SetColor(glm::vec4(color, 1.0f));
		scene->AddObject(object);
		return object;
	}

	static void AppendTransformedMesh(std::vector<fe::Vertex>& vertices,
		std::vector<unsigned int>& indices, const fe::Mesh<>& source,
		const glm::vec3& translation, const glm::quat& rotation, const glm::vec3& scale)
	{
		const unsigned int offset = static_cast<unsigned int>(vertices.size());
		const glm::vec3 inverseScale(
			std::abs(scale.x) > 1e-6f ? 1.0f / scale.x : 1.0f,
			std::abs(scale.y) > 1e-6f ? 1.0f / scale.y : 1.0f,
			std::abs(scale.z) > 1e-6f ? 1.0f / scale.z : 1.0f);
		for (auto vertex : source.vertices)
		{
			vertex.position = translation + rotation * glm::vec3(
				vertex.position.x * scale.x, vertex.position.y * scale.y, vertex.position.z * scale.z);
			const glm::vec3 localNormal(vertex.normal.x * inverseScale.x,
				vertex.normal.y * inverseScale.y, vertex.normal.z * inverseScale.z);
			vertex.normal = glm::normalize(rotation * localNormal);
			vertices.push_back(vertex);
		}
		for (unsigned int index : source.indices)
			indices.push_back(index + offset);
	}

	static fe::Mesh<> MakeConeMesh(float radius, float height, int sides = 8)
	{
		constexpr float pi = 3.14159265359f;
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		for (int i = 0; i < sides; ++i)
		{
			const float angle = 2.0f * pi * static_cast<float>(i) / static_cast<float>(sides);
			const float c = std::cos(angle);
			const float s = std::sin(angle);
			const glm::vec3 normal = glm::normalize(glm::vec3(c, s, 0.35f));
			vertices.emplace_back(radius * c, radius * s, 0.0f,
				normal.x, normal.y, normal.z, static_cast<float>(i) / sides, 0.0f);
		}
		const unsigned int tip = static_cast<unsigned int>(vertices.size());
		vertices.emplace_back(0.0f, 0.0f, height, 0.0f, 0.0f, 1.0f, 0.5f, 1.0f);
		const unsigned int baseCenter = static_cast<unsigned int>(vertices.size());
		vertices.emplace_back(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.5f, 0.5f);
		const unsigned int baseRing = static_cast<unsigned int>(vertices.size());
		for (int i = 0; i < sides; ++i)
		{
			const float angle = 2.0f * pi * static_cast<float>(i) / static_cast<float>(sides);
			vertices.emplace_back(radius * std::cos(angle), radius * std::sin(angle), 0.0f,
				0.0f, 0.0f, -1.0f, static_cast<float>(i) / sides, 0.0f);
		}
		for (int i = 0; i < sides; ++i)
		{
			const int next = (i + 1) % sides;
			indices.push_back(i); indices.push_back(next); indices.push_back(tip);
			indices.push_back(baseCenter); indices.push_back(baseRing + next); indices.push_back(baseRing + i);
		}
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	fe::Mesh<> MakeArrowMesh() const
	{
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		const glm::quat identity(1.0f, 0.0f, 0.0f, 0.0f);
		const float tailZ = -arrowLength_ * 0.5f;
		const float headLength = std::min(0.10f, arrowLength_ * 0.30f);
		const float shaftLength = arrowLength_ - headLength;
		AppendTransformedMesh(vertices, indices, fe::Primitives::GenerateCube(1.0f),
			glm::vec3(0.0f, 0.0f, tailZ + shaftLength * 0.5f), identity,
			glm::vec3(arrowRadius_ * 2.0f, arrowRadius_ * 2.0f, shaftLength));
		AppendTransformedMesh(vertices, indices, MakeConeMesh(arrowRadius_ * 1.8f, headLength),
			glm::vec3(0.0f, 0.0f, tailZ + shaftLength), identity, glm::vec3(1.0f));

		// Two thin fins make the tail readable without adding another object.
		const float finLength = arrowLength_ * 0.18f;
		const float finZ = tailZ + finLength * 0.65f;
		AppendTransformedMesh(vertices, indices, fe::Primitives::GenerateCube(1.0f),
			glm::vec3(0.0f, 0.0f, finZ), identity,
			glm::vec3(0.003f, arrowRadius_ * 3.0f, finLength));
		AppendTransformedMesh(vertices, indices, fe::Primitives::GenerateCube(1.0f),
			glm::vec3(0.0f, 0.0f, finZ), glm::angleAxis(glm::radians(90.0f), glm::vec3(0.0f, 0.0f, 1.0f)),
			glm::vec3(0.003f, arrowRadius_ * 3.0f, finLength));
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	static fe::ImageData MakeSolidColorImage(const glm::vec3& color)
	{
		fe::ImageData image;
		image.width = 1;
		image.height = 1;
		image.channels = 4;
		auto toByte = [](float value) {
			return static_cast<unsigned char>(std::lround(glm::clamp(value, 0.0f, 1.0f) * 255.0f));
		};
		image.pixels = {toByte(color.r), toByte(color.g), toByte(color.b), 255};
		return image;
	}

	fe::Mesh<> MakeTargetRegionMesh(float innerRadius, float outerRadius, bool includeSideWalls) const
	{
		constexpr int sides = 32;
		constexpr float pi = 3.14159265359f;
		const float halfThickness = targetThickness_ * 0.5f;
		innerRadius = glm::clamp(innerRadius, 0.0f, outerRadius);
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;

		auto addCapRing = [&](float radius, float z, float normalZ) {
			const unsigned int start = static_cast<unsigned int>(vertices.size());
			for (int i = 0; i < sides; ++i)
			{
				const float angle = 2.0f * pi * static_cast<float>(i) / sides;
				const float x = radius * std::cos(angle);
				const float y = radius * std::sin(angle);
				vertices.emplace_back(x, y, z, 0.0f, 0.0f, normalZ,
					0.5f + 0.5f * x / targetRadius_, 0.5f + 0.5f * y / targetRadius_);
			}
			return start;
		};
		auto addSideRing = [&](float radius, float z) {
			const unsigned int start = static_cast<unsigned int>(vertices.size());
			for (int i = 0; i < sides; ++i)
			{
				const float angle = 2.0f * pi * static_cast<float>(i) / sides;
				const float c = std::cos(angle);
				const float s = std::sin(angle);
				vertices.emplace_back(radius * c, radius * s, z,
					c, s, 0.0f, static_cast<float>(i) / sides, z > 0.0f ? 1.0f : 0.0f);
			}
			return start;
		};

		if (innerRadius <= 1e-6f)
		{
			const unsigned int frontCap = addCapRing(outerRadius, halfThickness, 1.0f);
			const unsigned int backCap = addCapRing(outerRadius, -halfThickness, -1.0f);
			const unsigned int frontCenter = static_cast<unsigned int>(vertices.size());
			vertices.emplace_back(0.0f, 0.0f, halfThickness, 0.0f, 0.0f, 1.0f, 0.5f, 0.5f);
			const unsigned int backCenter = static_cast<unsigned int>(vertices.size());
			vertices.emplace_back(0.0f, 0.0f, -halfThickness, 0.0f, 0.0f, -1.0f, 0.5f, 0.5f);
			unsigned int frontSide = 0;
			unsigned int backSide = 0;
			if (includeSideWalls)
			{
				frontSide = addSideRing(outerRadius, halfThickness);
				backSide = addSideRing(outerRadius, -halfThickness);
			}
			for (int i = 0; i < sides; ++i)
			{
				const int next = (i + 1) % sides;
				indices.push_back(frontCenter); indices.push_back(frontCap + i); indices.push_back(frontCap + next);
				indices.push_back(backCenter); indices.push_back(backCap + next); indices.push_back(backCap + i);
				if (includeSideWalls)
				{
					indices.push_back(backSide + i); indices.push_back(backSide + next); indices.push_back(frontSide + next);
					indices.push_back(backSide + i); indices.push_back(frontSide + next); indices.push_back(frontSide + i);
				}
			}
			return fe::Mesh<>(std::move(vertices), std::move(indices));
		}

		const unsigned int frontOuter = addCapRing(outerRadius, halfThickness, 1.0f);
		const unsigned int frontInner = addCapRing(innerRadius, halfThickness, 1.0f);
		const unsigned int backOuter = addCapRing(outerRadius, -halfThickness, -1.0f);
		const unsigned int backInner = addCapRing(innerRadius, -halfThickness, -1.0f);
		unsigned int frontOuterSide = 0;
		unsigned int backOuterSide = 0;
		if (includeSideWalls)
		{
			frontOuterSide = addSideRing(outerRadius, halfThickness);
			backOuterSide = addSideRing(outerRadius, -halfThickness);
		}
		for (int i = 0; i < sides; ++i)
		{
			const int next = (i + 1) % sides;
			// Front and back annulus caps.
			indices.push_back(frontOuter + i); indices.push_back(frontOuter + next); indices.push_back(frontInner + next);
			indices.push_back(frontOuter + i); indices.push_back(frontInner + next); indices.push_back(frontInner + i);
			indices.push_back(backOuter + i); indices.push_back(backInner + next); indices.push_back(backOuter + next);
			indices.push_back(backOuter + i); indices.push_back(backInner + i); indices.push_back(backInner + next);
			if (includeSideWalls)
			{
				// Only the exterior rim has side geometry; internal boundaries
				// are shared by the adjacent cap meshes.
				indices.push_back(backOuterSide + i); indices.push_back(backOuterSide + next); indices.push_back(frontOuterSide + next);
				indices.push_back(backOuterSide + i); indices.push_back(frontOuterSide + next); indices.push_back(frontOuterSide + i);
			}
		}
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	fe::Object* AddChildCube(fe::Object& parent, const char* name, glm::vec3 color)
	{
		auto child = std::make_unique<fe::Object>(fe::Primitives::GenerateCube(1.0f));
		child->name = name;
		child->color = color;
		child->isStatic = true;
		if (!child->meshes.empty())
			child->meshes[0]->SetColor(glm::vec4(color, 1.0f));
		fe::Object* result = child.get();
		parent.AddChild(std::move(child));
		return result;
	}

	static void SetSegment(fe::Object* object, const glm::vec3& a, const glm::vec3& b, float thickness)
	{
		if (!object)
			return;
		const glm::vec3 direction = b - a;
		const float length = glm::length(direction);
		if (length < 1e-6f)
		{
			object->visible = false;
			return;
		}
		object->visible = true;
		object->SetPosition((a + b) * 0.5f);
		object->SetOrientation(RotationFromTo(glm::vec3(0.0f, 0.0f, 1.0f), direction / length));
		object->SetScale(glm::vec3(thickness, thickness, length));
	}

	void CreateBow()
	{
		// The root owns the bow parts; local +Z is the shooting direction.
		bowRod_ = std::make_shared<fe::Object>();
		bowRod_->name = "Bow";
		bowRod_->isStatic = true;
		bowRod_->visible = false;
		scene->AddObject(bowRod_);
		bowGrip_ = AddChildCube(*bowRod_, "BowGrip", {0.45f, 0.28f, 0.14f});
		for (auto& part : bowLimbParts_)
			part = AddChildCube(*bowRod_, "BowLimb", {0.45f, 0.28f, 0.14f});
		for (auto& part : bowStringParts_)
			part = AddChildCube(*bowRod_, "BowString", {0.82f, 0.78f, 0.62f});

		bowArrow_ = AddMeshObject("BowArrow", MakeArrowMesh(),
			{0.90f, 0.88f, 0.72f}, playerSpawn + glm::vec3(-0.25f, 1.2f, -0.3f));
		bowArrow_->visible = false;
	}

	// A small cylinder along local Z, used for the inspection ammo models.
	static fe::Mesh<> MakeInspectionCylinder(float radius, float length, int sides = 12)
	{
		constexpr float pi = 3.14159265359f;
		sides = std::max(3, sides);
		const float halfLength = length * 0.5f;
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;

		// Two side rings, with radial normals.
		for (int ring = 0; ring < 2; ++ring)
		{
			const float z = ring == 0 ? -halfLength : halfLength;
			for (int i = 0; i < sides; ++i)
			{
				const float angle = 2.0f * pi * static_cast<float>(i) / static_cast<float>(sides);
				const float c = std::cos(angle);
				const float s = std::sin(angle);
				vertices.emplace_back(radius * c, radius * s, z, c, s, 0.0f,
					static_cast<float>(i) / static_cast<float>(sides), static_cast<float>(ring));
			}
		}

		// Duplicate the cap rings so the cap normals point along Z.
		const unsigned int lowerCenter = static_cast<unsigned int>(vertices.size());
		vertices.emplace_back(0.0f, 0.0f, -halfLength, 0.0f, 0.0f, -1.0f, 0.5f, 0.5f);
		const unsigned int lowerCap = static_cast<unsigned int>(vertices.size());
		for (int i = 0; i < sides; ++i)
		{
			const float angle = 2.0f * pi * static_cast<float>(i) / static_cast<float>(sides);
			vertices.emplace_back(radius * std::cos(angle), radius * std::sin(angle), -halfLength,
				0.0f, 0.0f, -1.0f, static_cast<float>(i) / static_cast<float>(sides), 0.0f);
		}
		const unsigned int upperCenter = static_cast<unsigned int>(vertices.size());
		vertices.emplace_back(0.0f, 0.0f, halfLength, 0.0f, 0.0f, 1.0f, 0.5f, 0.5f);
		const unsigned int upperCap = static_cast<unsigned int>(vertices.size());
		for (int i = 0; i < sides; ++i)
		{
			const float angle = 2.0f * pi * static_cast<float>(i) / static_cast<float>(sides);
			vertices.emplace_back(radius * std::cos(angle), radius * std::sin(angle), halfLength,
				0.0f, 0.0f, 1.0f, static_cast<float>(i) / static_cast<float>(sides), 1.0f);
		}

		const unsigned int upperRing = static_cast<unsigned int>(sides);
		for (int i = 0; i < sides; ++i)
		{
			const unsigned int current = static_cast<unsigned int>(i);
			const unsigned int next = static_cast<unsigned int>((i + 1) % sides);
			indices.push_back(current); indices.push_back(next); indices.push_back(upperRing + next);
			indices.push_back(current); indices.push_back(upperRing + next); indices.push_back(upperRing + current);
			indices.push_back(lowerCenter); indices.push_back(lowerCap + next); indices.push_back(lowerCap + current);
			indices.push_back(upperCenter); indices.push_back(upperCap + current); indices.push_back(upperCap + next);
		}
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	static fe::Mesh<> MakeInspectionBulletMesh()
	{
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		const glm::quat identity(1.0f, 0.0f, 0.0f, 0.0f);
		constexpr float radius = 0.018f;
		constexpr float bodyLength = 0.07f;
		AppendTransformedMesh(vertices, indices, MakeInspectionCylinder(radius, bodyLength),
			glm::vec3(0.0f), identity, glm::vec3(1.0f));
		AppendTransformedMesh(vertices, indices, MakeConeMesh(radius, 0.035f),
			glm::vec3(0.0f, 0.0f, bodyLength * 0.5f), identity, glm::vec3(1.0f));
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	static fe::Mesh<> MakeInspectionGunSlideMesh(float width, float height, float length, bool desertEagle)
	{
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		const glm::quat identity(1.0f, 0.0f, 0.0f, 0.0f);
		AppendTransformedMesh(vertices, indices, fe::Primitives::GenerateCube(1.0f),
			glm::vec3(0.0f), identity, glm::vec3(width, height, length));

		// Build the sights and serrations into the slide mesh so they move together.
		AppendTransformedMesh(vertices, indices, fe::Primitives::GenerateCube(1.0f),
			glm::vec3(0.0f, height * 0.5f + 0.012f, length * 0.32f), identity,
			glm::vec3(width * 0.25f, 0.025f, 0.035f));
		AppendTransformedMesh(vertices, indices, fe::Primitives::GenerateCube(1.0f),
			glm::vec3(0.0f, height * 0.5f + 0.012f, -length * 0.35f), identity,
			glm::vec3(width * 0.25f, 0.025f, 0.035f));
		const int serrationCount = desertEagle ? 5 : 3;
		for (int i = 0; i < serrationCount; ++i)
		{
			const float z = -length * 0.38f + static_cast<float>(i) * 0.018f;
			AppendTransformedMesh(vertices, indices, fe::Primitives::GenerateCube(1.0f),
				glm::vec3(0.0f, 0.0f, z), identity,
				glm::vec3(width * 1.02f, height * 0.65f, 0.008f));
		}
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	static fe::Mesh<> MakeInspectionMagazineMesh(bool desertEagle)
	{
		std::vector<fe::Vertex> vertices;
		std::vector<unsigned int> indices;
		const glm::quat identity(1.0f, 0.0f, 0.0f, 0.0f);
		auto addBox = [&](glm::vec3 position, glm::vec3 scale) {
			AppendTransformedMesh(vertices, indices, fe::Primitives::GenerateCube(1.0f),
				position, identity, scale);
		};

		if (desertEagle)
		{
			// Overlapping sections form one continuous, curved .50 AE-style body.
			addBox({0.0f, 0.065f, 0.0f}, {0.10f, 0.17f, 0.055f});
			addBox({0.0f, -0.065f, -0.02f}, {0.10f, 0.16f, 0.055f});
			addBox({0.0f, -0.18f, -0.05f}, {0.10f, 0.14f, 0.055f});
			addBox({0.0f, -0.255f, -0.06f}, {0.13f, 0.03f, 0.07f});
			addBox({0.0f, 0.155f, 0.0f}, {0.11f, 0.02f, 0.06f});
		}
		else
		{
			// A compact, continuous 9 mm Glock-style body with attached plates.
			addBox({0.0f, 0.0f, 0.0f}, {0.085f, 0.24f, 0.045f});
			addBox({0.0f, -0.125f, -0.008f}, {0.11f, 0.03f, 0.06f});
			addBox({0.0f, 0.125f, 0.0f}, {0.09f, 0.02f, 0.05f});
		}
		return fe::Mesh<>(std::move(vertices), std::move(indices));
	}

	std::shared_ptr<fe::Object> CreateInspectionMagazine(const char* name,
		const glm::vec3& position, const glm::quat& orientation, bool desertEagle)
	{
		if (!scene)
			return nullptr;
		const glm::vec3 color = desertEagle
			? glm::vec3(0.25f, 0.27f, 0.30f)
			: glm::vec3(0.08f, 0.09f, 0.10f);
		auto magazine = std::make_shared<fe::Object>(MakeInspectionMagazineMesh(desertEagle));
		magazine->name = name;
		magazine->color = color;
		magazine->isStatic = true;
		if (!magazine->meshes.empty())
			magazine->meshes[0]->SetColor(glm::vec4(color, 1.0f));
		magazine->SetPosition(position);
		magazine->SetOrientation(orientation);
		scene->AddObject(magazine);
		return magazine;
	}

	std::shared_ptr<fe::Object> CreateInspectionGun(const char* name,
		const glm::vec3& position, const glm::quat& orientation, bool desertEagle, size_t index)
	{
		if (!scene || index >= inspectionGuns_.size())
			return nullptr;

		auto gun = std::make_shared<fe::Object>();
		gun->name = name;
		gun->isStatic = true;
		gun->SetPosition(position);
		gun->SetOrientation(orientation);
		scene->AddObject(gun);
		inspectionGuns_[index] = gun;

		auto addGunPart = [&](const char* partName, glm::vec3 color, glm::vec3 partPosition, glm::vec3 scale) {
			auto* part = AddChildCube(*gun, partName, color);
			part->SetPosition(partPosition);
			part->SetScale(scale);
			return part;
		};

		const float slideLength = desertEagle ? 0.62f : 0.36f;
		const float slideWidth = desertEagle ? 0.13f : 0.10f;
		const float slideHeight = desertEagle ? 0.105f : 0.075f;
		const glm::vec3 slideRest(0.0f, desertEagle ? 0.055f : 0.055f,
			desertEagle ? 0.09f : 0.02f);
		const glm::vec3 slideColor = desertEagle
			? glm::vec3(0.42f, 0.44f, 0.47f)
			: glm::vec3(0.12f, 0.14f, 0.16f);
		const glm::vec3 frameColor = desertEagle
			? glm::vec3(0.10f, 0.11f, 0.13f)
			: glm::vec3(0.07f, 0.08f, 0.09f);
		const glm::vec3 gripColor = desertEagle
			? glm::vec3(0.12f, 0.10f, 0.08f)
			: glm::vec3(0.06f, 0.07f, 0.08f);

		// The slide has unit scale; its mesh contains the actual dimensions and details.
		auto slide = std::make_unique<fe::Object>(
			MakeInspectionGunSlideMesh(slideWidth, slideHeight, slideLength, desertEagle));
		slide->name = "Slide";
		slide->color = slideColor;
		slide->isStatic = true;
		if (!slide->meshes.empty())
			slide->meshes[0]->SetColor(glm::vec4(slideColor, 1.0f));
		fe::Object* slidePtr = slide.get();
		gun->AddChild(std::move(slide));
		slidePtr->SetPosition(slideRest);
		inspectionGunSlides_[index] = slidePtr;
		inspectionGunSlideRest_[index] = slideRest;
		inspectionGunSlideTravel_[index] = desertEagle ? 0.075f : 0.055f;
		inspectionGunSlideTimers_[index] = 0.0f;

		const float frameWidth = desertEagle ? 0.12f : 0.09f;
		const float frameHeight = desertEagle ? 0.09f : 0.075f;
		const float frameLength = desertEagle ? 0.58f : 0.30f;
		addGunPart("Frame", frameColor, {0.0f, desertEagle ? -0.035f : -0.025f, 0.09f},
			{frameWidth, frameHeight, frameLength});

		const float barrelLength = desertEagle ? 0.20f : 0.16f;
		const float barrelZ = desertEagle ? 0.29f : 0.23f;
		const float barrelRadius = desertEagle ? 0.065f : 0.045f;
		addGunPart("Barrel", {0.06f, 0.07f, 0.08f},
			{0.0f, slideRest.y, barrelZ}, {barrelRadius, barrelRadius, barrelLength});
		addGunPart("Muzzle", {0.03f, 0.03f, 0.035f},
			{0.0f, slideRest.y, barrelZ + barrelLength * 0.5f + 0.012f},
			{barrelRadius * 1.2f, barrelRadius * 1.2f, 0.025f});

		// Positive X rotation makes the grip lean backward, away from the muzzle.
		const float gripAngle = desertEagle ? 20.0f : 15.0f;
		auto* grip = addGunPart("Grip", gripColor,
			{0.0f, desertEagle ? -0.18f : -0.18f, desertEagle ? -0.175f : -0.13f},
			{desertEagle ? 0.11f : 0.09f, desertEagle ? 0.29f : 0.25f,
				desertEagle ? 0.13f : 0.11f});
		grip->SetOrientation(glm::angleAxis(
			glm::radians(gripAngle), glm::vec3(1.0f, 0.0f, 0.0f)));

		auto* gunMagazine = addGunPart("GunMagazine", {0.06f, 0.06f, 0.07f},
			{0.0f, desertEagle ? -0.22f : -0.19f, desertEagle ? -0.14f : -0.12f},
			{desertEagle ? 0.095f : 0.075f, desertEagle ? 0.24f : 0.20f,
				desertEagle ? 0.09f : 0.075f});
		gunMagazine->SetOrientation(glm::angleAxis(
			glm::radians(gripAngle), glm::vec3(1.0f, 0.0f, 0.0f)));

		addGunPart("TriggerGuardBottom", {0.05f, 0.05f, 0.06f},
			{0.0f, desertEagle ? -0.13f : -0.105f, 0.02f},
			{desertEagle ? 0.045f : 0.035f, 0.025f, desertEagle ? 0.20f : 0.16f});
		addGunPart("TriggerGuardFront", {0.05f, 0.05f, 0.06f},
			{0.0f, desertEagle ? -0.07f : -0.055f, desertEagle ? 0.12f : 0.09f},
			{desertEagle ? 0.045f : 0.035f, desertEagle ? 0.12f : 0.10f, 0.025f});
		addGunPart("Trigger", {0.04f, 0.04f, 0.05f}, {0.0f, -0.075f, 0.025f}, {0.025f, 0.06f, 0.025f});
		return gun;
	}

	void TriggerInspectionGunSlide(size_t index)
	{
		if (index >= inspectionGunSlideTimers_.size())
			return;
		inspectionGunSlideTimers_[index] = inspectionSlideDuration_;
	}

	void UpdateInspectionGunSlides(float dt)
	{
		dt = std::max(0.0f, dt);
		for (size_t i = 0; i < inspectionGunSlides_.size(); ++i)
		{
			auto* slide = inspectionGunSlides_[i];
			if (!slide)
				continue;
			float& remaining = inspectionGunSlideTimers_[i];
			remaining = std::max(0.0f, remaining - dt);
			const float t = inspectionSlideDuration_ > 0.0f
				? std::clamp((inspectionSlideDuration_ - remaining) / inspectionSlideDuration_, 0.0f, 1.0f)
				: 1.0f;
			// Rapid rearward travel followed by a slower return to battery.
			const float extension = t < 0.35f ? t / 0.35f : (1.0f - t) / 0.65f;
			const float offset = -inspectionGunSlideTravel_[i] * std::clamp(extension, 0.0f, 1.0f);
			slide->SetPosition(inspectionGunSlideRest_[i] + glm::vec3(0.0f, 0.0f, offset));
		}
	}

	// Desert Eagle inspection model.
	void CreateGunInspection()
	{
		if (!scene)
			return;

		// Left of the spawn and a little in front, where the player can inspect them.
		const glm::vec3 origin = playerSpawn + glm::vec3(-2.0f, 1.0f, -2.0f);
		const glm::quat inspectionRotation = glm::angleAxis(glm::radians(90.0f), glm::vec3(0.0f, 1.0f, 0.0f));
		CreateInspectionGun("InspectionDesertEagle", origin + glm::vec3(0.0f, -0.20f, 0.0f),
			inspectionRotation, true, 1);

		for (int i = 0; i < 3; ++i)
		{
			const float x = -0.45f + 0.22f * static_cast<float>(i);
			const std::string casingName = "InspectionCasing" + std::to_string(i);
			auto casing = AddMeshObject(casingName.c_str(), MakeInspectionCylinder(0.022f, 0.075f),
				{0.72f, 0.48f, 0.16f}, origin + glm::vec3(x, -0.65f, 0.45f));
			casing->SetOrientation(inspectionRotation);
			const std::string bulletName = "InspectionBullet" + std::to_string(i);
			auto bullet = AddMeshObject(bulletName.c_str(), MakeInspectionBulletMesh(),
				{0.55f, 0.58f, 0.62f}, origin + glm::vec3(x, -0.65f, 0.75f));
			bullet->SetOrientation(inspectionRotation);
		}

		// Compact display magazine.
		CreateInspectionMagazine("InspectionMagazine",
			origin + glm::vec3(0.45f, 0.05f, 0.45f), inspectionRotation, false);
	}

	std::shared_ptr<fe::Object> AddRangeBlock(const char* name, glm::vec3 color,
		glm::vec3 size, glm::vec3 position)
	{
		auto object = AddCube(name, color, 1.0f, position);
		object->SetScale(size);
		return object;
	}

	std::shared_ptr<fe::Object> AddRangeSegment(const char* name, glm::vec3 color,
		const glm::vec3& a, const glm::vec3& b, float thickness)
	{
		auto object = AddCube(name, color, 1.0f, (a + b) * 0.5f);
		SetSegment(object.get(), a, b, thickness);
		return object;
	}

	void CreateRangeBox(const std::string& name, const glm::vec3& center, int outwardSign)
	{
		const glm::vec3 wood{0.42f, 0.25f, 0.12f};
		const glm::vec3 darkWood{0.25f, 0.14f, 0.07f};
		constexpr float halfX = rangeBoxHalfWidth_;
		constexpr float halfY = 0.55f;
		constexpr float halfZ = 0.42f;

		// The inner side and top are open: targets emerge through the inner
		// side, while their vertical rods pass through the open top.
		AddRangeBlock((name + "Bottom").c_str(), darkWood,
			{halfX * 2.0f, 0.12f, halfZ * 2.0f}, center + glm::vec3(0.0f, -halfY, 0.0f));
		AddRangeBlock((name + "Back").c_str(), wood,
			{0.12f, halfY * 2.0f, halfZ * 2.0f},
			center + glm::vec3(outwardSign * halfX, 0.0f, 0.0f));
		AddRangeBlock((name + "SideA").c_str(), wood,
			{halfX * 2.0f, halfY * 2.0f, 0.12f}, center + glm::vec3(0.0f, 0.0f, -halfZ));
		AddRangeBlock((name + "SideB").c_str(), wood,
			{halfX * 2.0f, halfY * 2.0f, 0.12f}, center + glm::vec3(0.0f, 0.0f, halfZ));

		const float bottom = center.y - halfY;
		const float supportHeight = bottom - rangeGroundY_;
		if (supportHeight > 0.01f)
		{
			AddRangeBlock((name + "Support").c_str(), darkWood,
				{0.20f, supportHeight, 0.20f},
				{center.x, rangeGroundY_ + supportHeight * 0.5f, center.z});
		}
		AddRangeSegment((name + "RailSupport").c_str(), darkWood,
			{center.x + outwardSign * halfX, rangeGroundY_, center.z},
			{center.x + outwardSign * halfX, center.y + 0.85f, center.z}, 0.09f);
	}

	static bool FloorImageHasAlpha(const fe::ImageData& image)
	{
		if (image.channels != 4)
			return false;
		for (size_t i = 3; i < image.pixels.size(); i += 4)
			if (image.pixels[i] < 255)
				return true;
		return false;
	}

	static fe::ImageData CropFloorTextureTile(const fe::ImageData& sheet, int col, int rowFromTop,
		int xOffset = 0, int cropWidth = 16)
	{
		fe::ImageData out;
		constexpr int tileSize = 16;
		if (sheet.width < 3 * tileSize || sheet.height < 4 * tileSize ||
			sheet.channels <= 0 || sheet.pixels.empty() || col < 0 || col >= 3 ||
			rowFromTop < 0 || rowFromTop >= 4 || xOffset < 0 || cropWidth <= 0 ||
			xOffset + cropWidth > tileSize)
			return out;

		out.width = cropWidth;
		out.height = tileSize;
		out.channels = sheet.channels;
		const size_t rowBytes = static_cast<size_t>(cropWidth) * sheet.channels;
		out.pixels.resize(rowBytes * tileSize);
		const int srcX = col * tileSize + xOffset;
		// ImageLoader flips the source vertically; convert the requested
		// top-origin atlas row to the flipped pixel buffer.
		const int srcY = sheet.height - (rowFromTop + 1) * tileSize;
		for (int y = 0; y < tileSize; ++y)
		{
			const auto src = sheet.pixels.begin() +
				(static_cast<size_t>(srcY + y) * sheet.width + srcX) * sheet.channels;
			std::copy(src, src + rowBytes, out.pixels.begin() + static_cast<size_t>(y) * rowBytes);
		}
		return out;
	}

	std::shared_ptr<fe::Object> AddFloorSection(const char* name,
		float xMin, float xMax, float zMin, float zMax,
		const char* topPath, const fe::ImageData* topImage,
		const char* sidePath, bool fitTopU, bool leftSide, bool rightSide,
		bool frontSide = true, bool backSide = true,
		bool flipTopU = false, bool flipTopV = false, bool rotateTop = false,
		float topUOffset = 0.0f, float topVOffset = 0.0f)
	{
		const float width = xMax - xMin;
		const float depth = zMax - zMin;
		if (!scene || width <= 0.0f || depth <= 0.0f)
			return nullptr;
		constexpr float thickness = 0.20f;

		// One texture tile covers one metre, except transition strips where the
		// complete tile is fitted across the strip width. rotateTop swaps the
		// UV axes for transitions that run across X instead of Z.
		const float topU = fitTopU ? 1.0f : width;
		const float u0 = (flipTopU ? topU : 0.0f) + topUOffset;
		const float u1 = (flipTopU ? 0.0f : topU) + topUOffset;
		const float v0 = (flipTopV ? depth : 0.0f) + topVOffset;
		const float v1 = (flipTopV ? 0.0f : depth) + topVOffset;
		fe::CubeUVs topUVs{};
		topUVs.top = {u0, v0, u1, v1};
		auto topMesh = fe::Primitives::GenerateCube({fe::PlaneDirection::Top}, topUVs);
		if (rotateTop)
		{
			for (auto& vertex : topMesh.vertices)
				vertex.uv = {vertex.uv.y, vertex.uv.x};
		}
		if (topImage && !topImage->pixels.empty())
		{
			topMesh.loadTexture(*topImage, fe::TextureScaling::Nearest);
			if (FloorImageHasAlpha(*topImage))
				topMesh.SetHasTransparency(true);
		}
		else
		{
			topMesh.loadTexture(topPath, fe::TextureScaling::Nearest);
		}

		auto object = std::make_shared<fe::Object>();
		object->name = name;
		object->isStatic = true;
		object->SetPosition({(xMin + xMax) * 0.5f, rangeGroundY_ - thickness * 0.5f,
			(zMin + zMax) * 0.5f});
		object->SetScale({width, thickness, depth});
		object->PushMesh(std::move(topMesh));

		// Front/back and left/right faces are included only on the outside
		// perimeter, so adjacent floor sections do not duplicate interior faces.
		std::vector<fe::PlaneDirection> frontBackDirections;
		if (frontSide)
			frontBackDirections.push_back(fe::PlaneDirection::Front);
		if (backSide)
			frontBackDirections.push_back(fe::PlaneDirection::Back);
		if (!frontBackDirections.empty())
		{
			fe::CubeUVs frontBackUVs{};
			frontBackUVs.front = frontBackUVs.back = {0.0f, 0.0f, fitTopU ? 1.0f : width, 1.0f};
			auto frontBackMesh = fe::Primitives::GenerateCube(frontBackDirections, frontBackUVs);
			frontBackMesh.loadTexture(sidePath, fe::TextureScaling::Nearest);
			object->PushMesh(std::move(frontBackMesh));
		}

		if (leftSide)
		{
			fe::CubeUVs uv{};
			uv.left = {0.0f, 0.0f, depth, 1.0f};
			auto mesh = fe::Primitives::GenerateCube({fe::PlaneDirection::Left}, uv);
			mesh.loadTexture(sidePath, fe::TextureScaling::Nearest);
			object->PushMesh(std::move(mesh));
		}
		if (rightSide)
		{
			fe::CubeUVs uv{};
			uv.right = {0.0f, 0.0f, depth, 1.0f};
			auto mesh = fe::Primitives::GenerateCube({fe::PlaneDirection::Right}, uv);
			mesh.loadTexture(sidePath, fe::TextureScaling::Nearest);
			object->PushMesh(std::move(mesh));
		}
		scene->AddObject(object);
		return object;
	}

	void CreateFloor()
	{
		const fe::ImageData grassSheet = fe::ImageLoader::Load("resources/textures/grass_top.png", 4);
		const fe::ImageData grassTop = CropFloorTextureTile(grassSheet, 1, 1);
		const fe::ImageData transitionTexture =
			fe::ImageLoader::Load("resources/textures/grass_side.png", 4);
		const fe::ImageData grassCorner =
			fe::ImageLoader::Load("resources/textures/grass_corner.png", 4);

		const float leftBoxCenter = rangeCenter_.x - rangeBoxCenterOffset_;
		const float rightBoxCenter = rangeCenter_.x + rangeBoxCenterOffset_;
		const float leftInnerEdge = leftBoxCenter + rangeBoxHalfWidth_;
		const float rightInnerEdge = rightBoxCenter - rangeBoxHalfWidth_;

		constexpr float textureSize = 1.0f;
		constexpr float backwardExtension = 8.0f * textureSize;
		constexpr float rearExtension = 3.0f * textureSize;
		constexpr float sideExtension = 3.0f * textureSize;
		const float coreMinX = rangeCenter_.x - 10.0f;
		const float coreMaxX = rangeCenter_.x + 10.0f;
		const float coreMinZ = rangeCenter_.z - 4.0f * targetLaneSpacing_;
		const float coreMaxZ = playerSpawn.z + 2.0f;
		const float floorMinX = coreMinX - sideExtension;
		const float floorMaxX = coreMaxX + sideExtension;
		const float floorMinZ = coreMinZ - rearExtension;
		const float floorMaxZ = coreMaxZ + backwardExtension;
		const float rearTransitionMinZ = coreMinZ - textureSize;

		// Five by five texture tiles, with S in the second row of the diagram.
		// The top row is toward the targets (-Z), so S is centered on the spawn.
		const float cobblePatchSize = 5.0f * textureSize;
		const float cobbleMinX = playerSpawn.x - 2.5f * textureSize;
		const float cobbleMaxX = cobbleMinX + cobblePatchSize;
		const float cobbleMinZ = playerSpawn.z - 1.5f * textureSize;
		const float cobbleMaxZ = cobbleMinZ + cobblePatchSize;

		// The original cross-section continues through the core and the
		// eight-texture backward extension. The -Z end joins the rear cap;
		// the +Z end remains on the outside perimeter.
		// Cut the cobblestone patch out of the dirt and keep the dirt UVs aligned
		// across the four surrounding pieces. All patch edges are interior joins.
		AddFloorSection("FloorDirtBeforePatch", leftInnerEdge, rightInnerEdge,
			coreMinZ, cobbleMinZ, "resources/textures/dirt.png", nullptr,
			"resources/textures/dirt.png", false, false, false, false, false,
			false, false, false, 0.0f, 0.0f);
		AddFloorSection("FloorDirtAfterPatch", leftInnerEdge, rightInnerEdge,
			cobbleMaxZ, floorMaxZ, "resources/textures/dirt.png", nullptr,
			"resources/textures/dirt.png", false, false, false, true, false,
			false, false, false, 0.0f, cobbleMaxZ - coreMinZ);
		AddFloorSection("FloorDirtPatchLeft", leftInnerEdge, cobbleMinX,
			cobbleMinZ, cobbleMaxZ, "resources/textures/dirt.png", nullptr,
			"resources/textures/dirt.png", false, false, false, false, false,
			false, false, false, 0.0f, cobbleMinZ - coreMinZ);
		AddFloorSection("FloorDirtPatchRight", cobbleMaxX, rightInnerEdge,
			cobbleMinZ, cobbleMaxZ, "resources/textures/dirt.png", nullptr,
			"resources/textures/dirt.png", false, false, false, false, false,
			false, false, false, cobbleMaxX - leftInnerEdge, cobbleMinZ - coreMinZ);
		AddFloorSection("FloorCobblestonePatch", cobbleMinX, cobbleMaxX,
			cobbleMinZ, cobbleMaxZ, "resources/textures/cobblestone.png", nullptr,
			"resources/textures/cobblestone.png", false, false, false, false, false);
		AddFloorSection("FloorTransitionLeft", leftBoxCenter, leftInnerEdge, coreMinZ, floorMaxZ,
			"resources/textures/grass_side.png", &transitionTexture,
			"resources/textures/grass_side.png", true, false, false, true, false, true, false, true);
		AddFloorSection("FloorTransitionRight", rightInnerEdge, rightBoxCenter, coreMinZ, floorMaxZ,
			"resources/textures/grass_side.png", &transitionTexture,
			"resources/textures/grass_side.png", true, false, false, true, false, false, false, true);
		AddFloorSection("FloorGrassLeft", coreMinX, leftBoxCenter, coreMinZ, floorMaxZ,
			"resources/textures/grass.png", &grassTop,
			"resources/textures/grass_side.png", false, false, false, true, false);
		AddFloorSection("FloorGrassRight", rightBoxCenter, coreMaxX, coreMinZ, floorMaxZ,
			"resources/textures/grass.png", &grassTop,
			"resources/textures/grass_side.png", false, false, false, true, false);

		// The rear cap is one transition row followed by two grass rows.
		// Flipping V puts grass on the rear edge and dirt toward the old floor.
		// The corner image has grass on its top and right; flipping V, and U
		// for the left corner, makes those grass edges meet at the rear corners.
		AddFloorSection("FloorRearEdgeGrassLeft", coreMinX, leftBoxCenter,
			rearTransitionMinZ, coreMinZ, "resources/textures/grass.png", &grassTop,
			"resources/textures/grass_side.png", false, false, false, false, false);
		AddFloorSection("FloorRearCornerLeft", leftBoxCenter, leftInnerEdge,
			rearTransitionMinZ, coreMinZ, "resources/textures/grass_corner.png", &grassCorner,
			"resources/textures/grass_side.png", true, false, false, false, false, true, true);
		AddFloorSection("FloorRearTransition", leftInnerEdge, rightInnerEdge,
			rearTransitionMinZ, coreMinZ, "resources/textures/grass_side.png", &transitionTexture,
			"resources/textures/grass_side.png", false, false, false, false, false, false, true);
		AddFloorSection("FloorRearCornerRight", rightInnerEdge, rightBoxCenter,
			rearTransitionMinZ, coreMinZ, "resources/textures/grass_corner.png", &grassCorner,
			"resources/textures/grass_side.png", true, false, false, false, false, false, true);
		AddFloorSection("FloorRearEdgeGrassRight", rightBoxCenter, coreMaxX,
			rearTransitionMinZ, coreMinZ, "resources/textures/grass.png", &grassTop,
			"resources/textures/grass_side.png", false, false, false, false, false);
		AddFloorSection("FloorRearGrass", coreMinX, coreMaxX, floorMinZ, rearTransitionMinZ,
			"resources/textures/grass.png", &grassTop,
			"resources/textures/grass_side.png", false, false, false, false, true);

		// The side extensions are plain grass and span the complete new depth.
		AddFloorSection("FloorSideGrassLeft", floorMinX, coreMinX, floorMinZ, floorMaxZ,
			"resources/textures/grass.png", &grassTop,
			"resources/textures/grass_side.png", false, true, false, true, true);
		AddFloorSection("FloorSideGrassRight", coreMaxX, floorMaxX, floorMinZ, floorMaxZ,
			"resources/textures/grass.png", &grassTop,
			"resources/textures/grass_side.png", false, false, true, true, true);
	}

	void CreateShootingRange()
	{
		if (!scene || rangeCreated_)
			return;
		rangeCreated_ = true;
		rangeGroundY_ = playerSpawn.y - 1.0f;
		rangeCenter_ = playerSpawn + glm::vec3(0.0f, 1.4f, -6.0f);

		// Keep the box/rail mechanism and add the textured floor while the
		// surrounding scenery is reworked.
		const glm::vec3 iron{0.16f, 0.18f, 0.20f};
		for (size_t i = 0; i < rangeLanes_.size(); ++i)
		{
			const int laneNumber = static_cast<int>(i);
			auto& lane = rangeLanes_[i];
			// Keep B-E in their original positions. Move the original first lane
			// (lane 4) one spacing beyond E, giving B-C-D-E-A from spawn.
			const int lanePosition = (laneNumber == 4) ? -1 : laneNumber;
			lane.z = rangeCenter_.z + (lanePosition - 2) * targetLaneSpacing_;
			lane.targetY = rangeCenter_.y + ((laneNumber % 3) - 1) * 0.35f;
			lane.railY = lane.targetY + 0.85f;
			const float leftX = rangeCenter_.x - rangeBoxCenterOffset_;
			const float rightX = rangeCenter_.x + rangeBoxCenterOffset_;
			CreateRangeBox("TargetBoxLeft" + std::to_string(i),
				{leftX, lane.targetY, lane.z}, -1);
			CreateRangeBox("TargetBoxRight" + std::to_string(i),
				{rightX, lane.targetY, lane.z}, 1);
			// Reach the outer RailSupport posts instead of stopping at box centers.
			const float railLeftX = leftX - rangeBoxHalfWidth_;
			const float railRightX = rightX + rangeBoxHalfWidth_;
			AddRangeSegment(("TargetRail" + std::to_string(i)).c_str(), iron,
				{railLeftX, lane.railY, lane.z}, {railRightX, lane.railY, lane.z}, 0.065f);
		}
		CreateFloor();
	}
	




	static fe::xr::OpenXR::Hand XRHand(size_t index)
	{
		return index == 0 ? fe::xr::OpenXR::Hand::Left : fe::xr::OpenXR::Hand::Right;
	}

	static glm::quat RotationFromTo(const glm::vec3 &from, const glm::vec3 &to)
	{
		const float fromLen = glm::length(from);
		const float toLen = glm::length(to);
		if (fromLen < 1e-6f || toLen < 1e-6f)
			return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
		const glm::vec3 f = from / fromLen;
		const glm::vec3 t = to / toLen;
		const float c = glm::clamp(glm::dot(f, t), -1.0f, 1.0f);
		if (c > 0.9999f)
			return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
		if (c < -0.9999f)
		{
			glm::vec3 axis = glm::cross(glm::vec3(1.0f, 0.0f, 0.0f), f);
			if (glm::dot(axis, axis) < 1e-6f)
				axis = glm::cross(glm::vec3(0.0f, 1.0f, 0.0f), f);
			return glm::angleAxis(3.14159265359f, glm::normalize(axis));
		}
		return glm::angleAxis(std::acos(c), glm::normalize(glm::cross(f, t)));
	}

	static bool SegmentIntersectsAABB(const glm::vec3 &p0, const glm::vec3 &p1,
		const glm::vec3 &bmin, const glm::vec3 &bmax)
	{
		const glm::vec3 d = p1 - p0;
		float tmin = 0.0f;
		float tmax = 1.0f;
		for (int axis = 0; axis < 3; ++axis)
		{
			const float dir = d[axis];
			const float origin = p0[axis];
			if (std::abs(dir) < 1e-6f)
			{
				if (origin < bmin[axis] || origin > bmax[axis])
					return false;
			}
			else
			{
				const float inv = 1.0f / dir;
				float t1 = (bmin[axis] - origin) * inv;
				float t2 = (bmax[axis] - origin) * inv;
				if (t1 > t2) std::swap(t1, t2);
				tmin = std::max(tmin, t1);
				tmax = std::min(tmax, t2);
				if (tmin > tmax)
					return false;
			}
		}
		return true;
	}

	void HandleXRButtons()
	{
		auto &xr = GetOpenXR();
		if (xr.ConsumeButtonPress(fe::xr::OpenXR::Button::Y))
		{
#ifdef __EMSCRIPTEN__
			// Hot-reload the game module via the Fenix web host without closing XR.
			EM_ASM({
				if (typeof Module !== 'undefined' && Module.ccall) {
					// No-op marker so debugging in DevTools shows this frame's trigger.
				}
				var fn = (typeof window !== 'undefined')
					? (window.FenixWebXR && window.FenixWebXR.reloadGame
						? function () { return window.FenixWebXR.reloadGame(); }
						: (window.reloadGame ? function () { return window.reloadGame(); } : null))
					: null;
				if (fn) {
					Promise.resolve().then(fn).catch(function (err) {
						console.error('Y hot reload failed:', err);
					});
				} else if (typeof window !== 'undefined') {
					console.warn('Hot reload host unavailable; reloading page.');
					window.location.reload();
				}
			});
			fe::Log("[SuperShot] Y pressed: triggering web hot reload");
#else
			fe::Log("[SuperShot] Y pressed: hot reload is only available in WebXR builds");
#endif
		}

		if (xr.ConsumeButtonPress(fe::xr::OpenXR::Button::X))
		{
			// X toggles immersive passthrough mode (real world blended with scene).
			if (IsPassthroughSupported())
			{
				TogglePassthrough();
				fe::Log(std::string("[SuperShot] X pressed: passthrough ") + (IsPassthroughEnabled() ? "on" : "off"));
			}
			else
			{
				fe::Log("[SuperShot] X pressed: passthrough not supported by runtime");
			}
		}
	}

	void UpdateControllerCubes(float dt)
	{
		const auto input = GetWorldInputState();
		HandleXRButtons();

		const glm::vec3 gripPos[2] = {input.leftGripPosition, input.rightGripPosition};
		const glm::quat gripRot[2] = {input.leftGripOrientation, input.rightGripOrientation};
		const bool poseActive[2] = {input.leftGripPoseActive, input.rightGripPoseActive};
		auto &xr = GetOpenXR();
		const bool gripDown[2] = {
			xr.IsGripPressed(fe::xr::OpenXR::Hand::Left), xr.IsGripPressed(fe::xr::OpenXR::Hand::Right)};
		const float cubeExtent = 0.08f;

		auto findTouched = [&](const glm::vec3 &pos, float scale) {
			std::shared_ptr<fe::Object> best;
			float bestDist = std::numeric_limits<float>::max();
			for (const auto &object : grabbable_)
			{
				if (!object) continue;
				const float reach = cubeExtent * scale + ballRadius_ * object->state.scale.x;
				const float dist = glm::length(pos - object->state.position);
				if (dist <= reach && dist < bestDist)
				{
					best = object;
					bestDist = dist;
				}
			}
			return best;
		};

		for (size_t i = 0; i < 2; ++i)
		{
			auto &hand = hands_[i];
			if (!poseActive[i])
			{
				hand.hasPrev = false;
				hand.velocity = glm::vec3(0.0f);
				hand.angularVelocity = glm::vec3(0.0f);
			}
			else
			{
				if (hand.hasPrev && dt > 1e-5f)
				{
					hand.velocity = glm::mix(hand.velocity, (gripPos[i] - hand.prevPos) / dt, 0.75f);
					glm::quat delta = gripRot[i] * glm::inverse(hand.prevRot);
					if (delta.w < 0.0f)
						delta = glm::quat(-delta.w, -delta.x, -delta.y, -delta.z);
					const float angle = 2.0f * std::acos(std::clamp(delta.w, -1.0f, 1.0f));
					const glm::vec3 axis(delta.x, delta.y, delta.z);
					const float axisLength = glm::length(axis);
					hand.angularVelocity = (axisLength > 1e-6f && angle > 1e-6f)
						? glm::mix(hand.angularVelocity, axis / axisLength * (angle / dt), 0.5f)
						: glm::vec3(0.0f);
				}
				hand.prevPos = gripPos[i];
				hand.prevRot = gripRot[i];
				hand.hasPrev = true;
			}

			if (!hand.cube)
				continue;
			const bool followsModel = handModels_[i] && handModels_[i]->IsLoaded();
			hand.cube->visible = (i == 1) && poseActive[i] && !followsModel;
			if (!poseActive[i])
			{
				hand.touching = false;
				continue;
			}
			hand.cube->SetPosition(gripPos[i]);
			hand.cube->SetOrientation(gripRot[i]);

			const bool holding = grabbed_ && grabbedHand_ == static_cast<int>(i);
			const bool hit = holding || findTouched(gripPos[i], hand.scale) != nullptr;
			if (hit && !holding)
			{
				hand.scale = std::min(hand.scale + 0.2f * dt, 1.35f);
				if (!hand.touching)
					xr.TriggerHaptic(XRHand(i), 0.25f, 0.05f);
			}
			else if (!hit)
			{
				hand.scale = std::max(hand.scale - 0.5f * dt, 1.0f);
			}
			hand.touching = hit;
			hand.cube->SetScale(glm::vec3(hand.scale));
		}

		// Keep the hands at controller grip poses; the right aim pose drives the laser.
		const glm::quat handRotationOffset = glm::angleAxis(glm::radians(-90.0f), glm::vec3(1.0f, 0.0f, 0.0f));
		const float gripValues[2] = {input.leftGripValue, input.rightGripValue};
		for (size_t i = 0; i < 2; ++i)
		{
			auto& model = handModels_[i];
			if (!model || !model->IsLoaded()) continue;
			auto handRoot = model->GetRoot();
			const bool active = poseActive[i];
			handRoot->visible = (i == 1) && active;
			if (active)
			{
				handRoot->SetPosition(gripPos[i]);
				handRoot->SetOrientation(gripRot[i] * handRotationOffset);
				// Mirror the same model on X for the left hand.
				const glm::vec3 scale = (i == 0)
					? glm::vec3(-handScale_, handScale_, handScale_)
					: glm::vec3(handScale_);
				handRoot->SetScale(scale);
				handRoot->modelMatrixDirty = true;
			}
			model->SetGrip(gripValues[i]);
		}
		
		const bool useAim = input.rightAimPoseActive;
		const glm::vec3 aimPos = useAim ? input.rightAimPosition : gripPos[1];
		const glm::quat aimRot = useAim ? input.rightAimOrientation : gripRot[1];

		UpdateBow(dt, input, gripPos, gripRot, poseActive, gripDown, aimPos, aimRot, useAim || poseActive[1]);

		if (grabbed_)
		{
			const size_t i = static_cast<size_t>(grabbedHand_);
			if (!gripDown[i] || !poseActive[i])
				ReleaseGrabbedObject();
			return;
		}

		for (size_t i = 0; i < 2; ++i)
			if (gripDown[i] && poseActive[i]) {
				// Right grip is reserved for bow pulling while the bow is active.
				if (i == 1 && bowRod_ && bowRod_->visible)
					continue;
				std::shared_ptr<fe::Object> object = findTouched(gripPos[i], hands_[i].scale);
				if (object)
				{
					GrabObject(object, static_cast<int>(i), gripPos[i], gripRot[i]);
					break;
				}
			}


	}

	void UpdateBow(float dt,
		const fe::xr::OpenXR::InputState &input,
		const glm::vec3 gripPos[2], const glm::quat gripRot[2], const bool poseActive[2], const bool gripDown[2],
		const glm::vec3 &rightAimPos, const glm::quat &rightAimRot, bool rightAimActive)
	{
		if (!bowRod_)
			return;

		auto &xr = GetOpenXR();
		// Fallback for platforms where squeeze/grip isn't exposed the same way:
		// allow right trigger to grab/pull too.
		const bool rightGripNow = gripDown[1]; // grip only; trigger should not fire the bow
		const bool rightGripPressed = rightGripNow && !bowRightGripWasDown_;
		const bool rightGripReleased = !rightGripNow && bowRightGripWasDown_;

		// Some WebXR runtimes expose aim poses more reliably than grip poses.
		const bool rightPoseActive = poseActive[1] || rightAimActive;
		const glm::vec3 rightPos = poseActive[1] ? gripPos[1] : rightAimPos;
		// const glm::quat rightRot = poseActive[1] ? gripRot[1] : rightAimRot; // reserved for future bow-hand alignment

		const bool leftActive = poseActive[0];
		bowRod_->visible = leftActive;
		if (!leftActive)
		{
			if (rightGripPressed)
				fe::Log("[SuperShot] Right grip/trigger pressed but left hand/bow not active");
			if (rightGripReleased)
				fe::Log("[SuperShot] Right grip/trigger released (left hand/bow not active)");
			StopBowDrawSound();
			bowGrabbed_ = false;
			bowPull_ = 0.0f;
			bowGrabPullOffset_ = 0.0f;
			bowHapticLastStep_ = 0;
			bowRightGripWasDown_ = rightGripNow;
			if (bowArrow_)
				bowArrow_->visible = false;
			return;
		}

		const glm::quat leftRot = gripRot[0];
		const glm::vec3 leftPos = gripPos[0];
		// Use pointer/aim space for natural forward direction (same as ray cast).
		const bool leftAimActive = input.leftAimPoseActive;
		// Nudge aim slightly left from the controller ray so holding the bow out feels natural.
		const glm::quat aimYawLeft = glm::angleAxis(glm::radians(18.0f), glm::vec3(0.0f, 1.0f, 0.0f));
		const glm::quat bowAimRot = (leftAimActive ? input.leftAimOrientation : leftRot) * aimYawLeft;
		const glm::vec3 forwardDir = glm::normalize(bowAimRot * glm::vec3(0.0f, 0.0f, -1.0f)); // pointer forward
		const glm::vec3 backDir = -forwardDir;
		const glm::vec3 upDir = glm::normalize(bowAimRot * glm::vec3(0.0f, 1.0f, 0.0f));
		// Bow/arrow are attached to the left hand position, but oriented like the pointer.
		// Local +Z becomes pointer-forward; local +Y stays up.
		const glm::quat pointerOrient = bowAimRot * glm::angleAxis(glm::radians(180.0f), glm::vec3(0.0f, 1.0f, 0.0f));
		const glm::vec3 bowCenter = leftPos + upDir * (-0.02f);
		const glm::vec3 tip = bowCenter;
		constexpr float bowCurve = -0.045f;
		const glm::vec3 nockRest = bowCenter + forwardDir * bowCurve;
		const glm::vec3 arrowRestPos = nockRest + forwardDir * (arrowLength_ * 0.5f);

		// Distance from right hand to the arrow segment (makes grabbing forgiving).
		const auto distToSegment = [&](const glm::vec3 &p) {
			const glm::vec3 a = arrowRestPos - forwardDir * (arrowLength_ * 0.5f);
			const glm::vec3 b = arrowRestPos + forwardDir * (arrowLength_ * 0.5f);
			const glm::vec3 ab = b - a;
			const float ab2 = glm::dot(ab, ab);
			const float t = ab2 > 1e-6f ? std::clamp(glm::dot(p - a, ab) / ab2, 0.0f, 1.0f) : 0.0f;
			const glm::vec3 closest = a + ab * t;
			return glm::length(p - closest);
		};

		if (rightGripPressed)
		{
			fe::Log("[SuperShot] Right grip/trigger pressed (bow hand active=" + std::string(rightPoseActive ? "1" : "0")
				+ ", gripPose=" + std::string(poseActive[1] ? "1" : "0")
				+ ", aimPose=" + std::string(rightAimActive ? "1" : "0")
				+ ", leftActive=1)");
			std::cout << "[SuperShot] Right grip/trigger pressed bowHandActive=" << (rightPoseActive ? 1 : 0)
				<< " gripPose=" << (poseActive[1] ? 1 : 0)
				<< " aimPose=" << (rightAimActive ? 1 : 0)
				<< " trigger=" << (xr.IsButtonHeld(fe::xr::OpenXR::Button::RightTrigger) ? 1 : 0)
				<< " squeeze=" << (gripDown[1] ? 1 : 0) << std::endl;
		}
		if (rightGripReleased)
		{
			fe::Log("[SuperShot] Right grip/trigger released (bowGrabbed=" + std::string(bowGrabbed_ ? "1" : "0") + ", pull=" + std::to_string(bowPull_) + ")");
			std::cout << "[SuperShot] Right grip/trigger released bowGrabbed=" << (bowGrabbed_ ? 1 : 0)
				<< " pull=" << bowPull_ << std::endl;
		}

		if (bowGrabbed_ && (!rightPoseActive || !rightGripNow))
		{
			StopBowDrawSound();

			if (bowPull_ >= bowMinPullToFire_)
			{
				const float releasePullRatio = bowMaxPull_ > 0.0f ? (bowPull_ / bowMaxPull_) : 0.0f;
				fe::Log("[SuperShot] Bow shoot release (pull=" + std::to_string(bowPull_) + ")");
				std::cout << "[SuperShot] Bow shoot release pull=" << bowPull_ << std::endl;
				FireArrow(arrowRestPos + backDir * bowPull_, forwardDir, releasePullRatio);
			}
			else
			{
				fe::Log("[SuperShot] Bow released without firing (pull too small)");
				std::cout << "[SuperShot] Bow released without firing pull=" << bowPull_ << std::endl;
				// Released without drawing/firing: explicitly stop any lingering continuous haptics.
				xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.0f, 0.0f);
				xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.0f, 0.0f);
			}
			bowGrabbed_ = false;
			bowPull_ = 0.0f;
			bowGrabPullOffset_ = 0.0f;
			bowHapticLastStep_ = 0;
		}

		if (!bowGrabbed_)
		{
			const bool rightCanGrab = rightPoseActive && rightGripNow && !grabbed_;
			if (rightGripPressed && rightPoseActive && !rightCanGrab && grabbed_)
				fe::Log("[SuperShot] Bow grab blocked: other object already grabbed");
			if (rightGripPressed && !rightPoseActive)
				fe::Log("[SuperShot] Bow grab blocked: right hand pose not active");

			if (rightCanGrab)
			{
				const float grabDist = distToSegment(rightPos);
				const float tipDist = glm::length(rightPos - tip);
				const float nockDist = glm::length(rightPos - nockRest);
				if (rightGripPressed)
				{
					fe::Log("[SuperShot] Bow grab attempt: segDist=" + std::to_string(grabDist)
						+ " tipDist=" + std::to_string(tipDist)
						+ " nockDist=" + std::to_string(nockDist)
						+ " radius=" + std::to_string(bowGrabRadius_));
					std::cout << "[SuperShot] Bow grab attempt segDist=" << grabDist
						<< " tipDist=" << tipDist
						<< " nockDist=" << nockDist
						<< " radius=" << bowGrabRadius_ << std::endl;
				}

				// Easier to grab on press; also allow hold-in-range as fallback.
				const bool inRange = (grabDist < bowGrabRadius_ || tipDist < bowGrabRadius_ || nockDist < (bowGrabRadius_ * 0.75f));
				if (inRange && (rightGripPressed || rightGripNow))
				{
					bowGrabbed_ = true;
					// Remember where on the rod the hand grabbed so pulling works from middle/tip too.
					bowGrabPullOffset_ = glm::dot(rightPos - nockRest, backDir);
					bowPull_ = 0.0f;
					bowHapticLastStep_ = 0;
					fe::Log("[SuperShot] Bow GRABBED");
					std::cout << "[SuperShot] Bow GRABBED offset=" << bowGrabPullOffset_ << std::endl;
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.18f, 0.04f);
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.12f, 0.03f);
				}
				else if (rightGripPressed)
				{
					fe::Log("[SuperShot] Bow grab missed (out of range)");
					std::cout << "[SuperShot] Bow grab missed (out of range)" << std::endl;
				}
			}
		}
		else
		{
			// Pull by moving the right hand toward the player along the rod axis.
			const float rawPull = glm::dot(rightPos - nockRest, backDir) - bowGrabPullOffset_;
			bowPull_ = std::clamp(rawPull, 0.0f, bowMaxPull_);
			const float pullRatio = bowMaxPull_ > 0.0f ? (bowPull_ / bowMaxPull_) : 0.0f;
			// Stretch sound only starts once the draw reaches the fireable threshold.
			if (bowPull_ >= bowMinPullToFire_)
				StartBowDrawSound();
			else
				StopBowDrawSound();
			if (bowPull_ > 0.0f)
			{
				// One hard thud per pull step crossed, whether pulling back or letting up,
				// so the number of clicks matches how far the string is drawn.
				const int pullStep = static_cast<int>(std::floor(bowPull_ / bowHapticStep_));
				if (pullStep != bowHapticLastStep_)
				{
					bowHapticLastStep_ = pullStep;
					// Threshold thuds: stronger as pull increases.
					const float thudAmp = 0.35f + 0.65f * pullRatio * pullRatio;
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, thudAmp, 0.04f);
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.08f + 0.12f * pullRatio, 0.03f);
				}
				else
				{
					// Light continuous tension feedback, intensifying with pull.
					// Right hand toned down; left hand keeps a supporting feel.
					const float tension = pullRatio * pullRatio;
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.01f + 0.10f * tension, 1.0f);
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.02f + 0.18f * tension, 1.0f);
				}
			}
			else
			{
				// No pull: do not emit continuous haptics.
				bowHapticLastStep_ = 0;
			}
		}

		bowRightGripWasDown_ = rightGripNow;

		// Pose the bow in its local frame. The string is two segments meeting at
		// the pulled nock, so it bends instead of remaining a rigid rectangle.
		bowRod_->SetPosition(bowCenter);
		bowRod_->SetOrientation(pointerOrient);
		bowRod_->SetScale(glm::vec3(1.0f));
		bowRod_->visible = leftActive;
		if (bowGrip_)
			bowGrip_->SetScale(glm::vec3(0.05f, 0.12f, 0.045f));

		const float halfLength = bowRodLength_ * 0.5f;
		const glm::vec3 gripLocal(0.0f, 0.0f, 0.0f);
		const glm::vec3 upperMiddle(0.0f, halfLength * 0.5f, bowCurve * 0.25f);
		const glm::vec3 upperTip(0.0f, halfLength, bowCurve);
		const glm::vec3 lowerMiddle(0.0f, -halfLength * 0.5f, bowCurve * 0.25f);
		const glm::vec3 lowerTip(0.0f, -halfLength, bowCurve);
		const glm::vec3 nockLocal(0.0f, 0.0f, bowCurve - bowPull_);
		SetSegment(bowLimbParts_[0], gripLocal, upperMiddle, 0.022f);
		SetSegment(bowLimbParts_[1], upperMiddle, upperTip, 0.022f);
		SetSegment(bowLimbParts_[2], gripLocal, lowerMiddle, 0.022f);
		SetSegment(bowLimbParts_[3], lowerMiddle, lowerTip, 0.022f);
		SetSegment(bowStringParts_[0], upperTip, nockLocal, 0.006f);
		SetSegment(bowStringParts_[1], lowerTip, nockLocal, 0.006f);

		// Always-ready arrow: its tail is at the nock and its tip points forward.
		const glm::vec3 arrowPos = arrowRestPos + backDir * bowPull_;
		if (bowArrow_)
		{
			bowArrow_->SetPosition(arrowPos);
			bowArrow_->SetOrientation(pointerOrient);
			bowArrow_->SetScale(glm::vec3(1.0f));
			bowArrow_->visible = leftActive;
		}
	}

	static glm::quat IntegrateOrientation(const glm::quat& orientation,
		const glm::vec3& angularVelocity, float dt)
	{
		const float speed = glm::length(angularVelocity);
		if (speed < 1e-5f || dt <= 0.0f)
			return orientation;
		return glm::normalize(glm::angleAxis(speed * dt, angularVelocity / speed) * orientation);
	}

	static void SetObjectAlpha(fe::Object& object, float alpha)
	{
		alpha = glm::clamp(alpha, 0.0f, 1.0f);
		object.visible = alpha > 0.0f;
		for (auto& mesh : object.meshes)
		{
			const glm::vec4 color = mesh->GetColor();
			mesh->SetColor(glm::vec4(color.r, color.g, color.b, alpha));
			mesh->SetHasTransparency(alpha < 0.999f);
		}
		for (auto& child : object.children)
			SetObjectAlpha(*child, alpha);
	}

	void BeginFade(bool& fading, float& remaining)
	{
		if (!fading)
		{
			fading = true;
			remaining = fadeDuration_;
		}
	}

	float AdvanceFade(bool fading, float& remaining, float dt) const
	{
		if (!fading)
			return 1.0f;
		remaining = std::max(0.0f, remaining - dt);
		return fadeDuration_ > 0.0f ? remaining / fadeDuration_ : 0.0f;
	}

	static bool SegmentTriangleHit(const glm::vec3& p0, const glm::vec3& p1,
		const glm::vec3& a, const glm::vec3& b, const glm::vec3& c, float& hitT)
	{
		const glm::vec3 direction = p1 - p0;
		const glm::vec3 edge1 = b - a;
		const glm::vec3 edge2 = c - a;
		const glm::vec3 pvec = glm::cross(direction, edge2);
		const float determinant = glm::dot(edge1, pvec);
		if (std::abs(determinant) < 1e-7f)
			return false;
		const float inverseDeterminant = 1.0f / determinant;
		const glm::vec3 tvec = p0 - a;
		const float u = glm::dot(tvec, pvec) * inverseDeterminant;
		if (u < 0.0f || u > 1.0f)
			return false;
		const glm::vec3 qvec = glm::cross(tvec, edge1);
		const float v = glm::dot(direction, qvec) * inverseDeterminant;
		if (v < 0.0f || u + v > 1.0f)
			return false;
		const float t = glm::dot(edge2, qvec) * inverseDeterminant;
		if (t < 0.0f || t > 1.0f)
			return false;
		hitT = t;
		return true;
	}

	static bool PointInsideTarget(const glm::vec3& point, float radius, float halfThickness)
	{
		constexpr int sides = 32;
		constexpr float pi = 3.14159265359f;
		const float apothem = radius * std::cos(pi / sides);
		constexpr float epsilon = 1e-4f;
		// This remains a whole-target test; individual rings are not classified.
		for (int i = 0; i < sides; ++i)
		{
			const float angle = 2.0f * pi * (static_cast<float>(i) + 0.5f) / sides;
			const float normalX = std::cos(angle);
			const float normalY = std::sin(angle);
			if (point.x * normalX + point.y * normalY > apothem + epsilon)
				return false;
		}
		return std::abs(point.z) <= halfThickness + epsilon;
	}

	bool SweepArrowTarget(const ArrowShot& arrow, const TargetState& target,
		float& hitT, glm::vec3& hitLocal) const
	{
		if (!arrow.object || !target.object || target.object->meshes.empty())
			return false;

		const glm::vec3 localTip(0.0f, 0.0f, arrowLength_ * 0.5f);
		const glm::vec3 previousTip = arrow.prevPos + arrow.prevOrientation * localTip;
		const glm::vec3 currentTip = arrow.object->state.position + arrow.object->state.orientation * localTip;
		const glm::quat inversePrevious = glm::inverse(target.prevOrientation);
		const glm::quat inverseCurrent = glm::inverse(target.object->state.orientation);
		const glm::vec3 p0 = inversePrevious * (previousTip - target.prevPos);
		const glm::vec3 p1 = inverseCurrent * (currentTip - target.object->state.position);
		const float broadXY = targetRadius_ + arrowRadius_;
		const float broadZ = targetThickness_ * 0.5f + arrowRadius_;
		if (!SegmentIntersectsAABB(p0, p1,
			glm::vec3(-broadXY, -broadXY, -broadZ), glm::vec3(broadXY, broadXY, broadZ)))
			return false;

		float bestT = 1.1f;
		bool found = false;
		// All ring meshes belong to one target for now. Keep the nearest triangle
		// hit across every mesh without classifying individual rings.
		for (const auto& mesh : target.object->meshes)
		{
			std::vector<glm::vec3> vertices;
			mesh->GetPositions(vertices);
			const auto& indices = mesh->GetIndices();
			for (size_t i = 0; i + 2 < indices.size(); i += 3)
			{
				float candidateT = 0.0f;
				if (SegmentTriangleHit(p0, p1, vertices[indices[i]], vertices[indices[i + 1]],
					vertices[indices[i + 2]], candidateT) && candidateT < bestT)
				{
					bestT = candidateT;
					found = true;
				}
			}
		}
		if (!found)
		{
			if (!PointInsideTarget(p1, targetRadius_, targetThickness_ * 0.5f))
				return false;
			bestT = 1.0f;
		}
		hitT = bestT;
		hitLocal = p0 + (p1 - p0) * bestT;
		return true;
	}

	void AttachArrow(ArrowShot& arrow, TargetState& target, const glm::vec3& hitLocal)
	{
		if (!arrow.object || !target.object)
			return;
		const glm::vec3 targetPosition = target.object->state.position;
		const glm::quat targetOrientation = target.object->state.orientation;
		const glm::vec3 hitWorld = targetPosition + targetOrientation * hitLocal;
		const glm::quat arrowOrientation = arrow.object->state.orientation;
		const glm::vec3 arrowCenter = hitWorld - arrowOrientation * glm::vec3(0.0f, 0.0f, arrowLength_ * 0.5f);
		const glm::vec3 incomingVelocity = arrow.velocity;

		if (!target.fading)
		{
			target.fading = true;
			target.falling = true;
			target.fadeRemaining = fadeDuration_;
			target.alpha = 1.0f;
		}
		// A hit releases the target from its vertical rod. The carriage keeps
		// travelling, while the target keeps the impulse and falls independently.
		target.attachedToRod = false;
		target.object->isStatic = false;
		target.velocity += incomingVelocity * (arrowMass_ / targetMass_) * momentumTransfer_;
		const glm::vec3 offset = hitWorld - targetPosition;
		target.angularVelocity += glm::cross(offset, incomingVelocity)
			* (arrowMass_ / targetMass_) * 0.5f;
		const float spin = glm::length(target.angularVelocity);
		if (spin > 8.0f)
			target.angularVelocity = target.angularVelocity / spin * 8.0f;

		arrow.stuck = true;
		{
			audio_.play("arrow_impact", fe::Random::NextFloat(0.9f, 1.1f));
		}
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
		arrow.alpha = fadeDuration_ > 0.0f ? arrow.fadeRemaining / fadeDuration_ : 0.0f;
		SetObjectAlpha(*arrow.object, arrow.alpha);
		SetObjectAlpha(*target.object, target.alpha);
		GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.4f, 0.04f);
		GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.2f, 0.03f);
	}

	void FireDesktopArrow()
	{
		if (!camera)
			return;
		// Desktop firing has no bow-draw gesture; FireArrow plays the shot sound.
		StopBowDrawSound();
		// Fire from just in front of the camera along the aim direction, full draw.
		FireArrow(camera->GetPos() + camera->front * 0.5f, camera->front, 1.0f);
	}

	void FireArrow(const glm::vec3 &spawnPos, const glm::vec3 &dir, float pullRatio)
	{
		pullRatio = std::clamp(pullRatio, 0.0f, 1.0f);
		if (pullRatio <= 0.01f || glm::length(dir) < 1e-6f)
			return;

		audio_.play("bow_release", fe::Random::NextFloat(0.9f, 1.1f));

		const glm::vec3 aimDir = glm::normalize(dir);
		auto arrow = AddMeshObject("Arrow", MakeArrowMesh(),
			{0.90f, 0.88f, 0.72f}, spawnPos);
		arrow->isStatic = false;
		arrow->SetScale(glm::vec3(1.0f));
		arrow->SetOrientation(RotationFromTo(glm::vec3(0.0f, 0.0f, 1.0f), aimDir));

		ArrowShot shot;
		shot.object = arrow;
		shot.prevPos = spawnPos;
		shot.prevOrientation = arrow->state.orientation;
		const float speed = 10.0f + (arrowMaxSpeed_ - 10.0f) * pullRatio * pullRatio;
		shot.velocity = aimDir * speed;
		shot.life = arrowLifeSeconds_;
		arrows_.push_back(std::move(shot));
		// Release "thump": stronger on the bow hand, toned down on the draw hand.
		GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.25f + 0.55f * pullRatio, 0.09f);
		GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.08f + 0.25f * pullRatio, 0.05f);
	}

	void SpawnTarget()
	{
		if (!rangeCreated_)
			CreateShootingRange();
		if (!rangeCreated_)
			return;

		const size_t targetId = nextTargetId_++;
		const size_t laneIndex = targetId % rangeLanes_.size();
		const auto& lane = rangeLanes_[laneIndex];
		const std::string targetName = "Target" + std::to_string(targetId);
		const bool fromLeft = (laneIndex % 2) == 0;
		const float direction = fromLeft ? 1.0f : -1.0f;
		const float entryX = rangeCenter_.x - direction * rangeBoxCenterOffset_;
		const float exitX = rangeCenter_.x + direction * rangeBoxCenterOffset_;
		const glm::vec3 pos(entryX, lane.targetY, lane.z);
		const glm::vec3 railPoint(entryX, lane.railY, lane.z);
		const float middleRadius = targetRadius_ * (2.0f / 3.0f);
		const float innerRadius = targetRadius_ * (1.0f / 3.0f);
		const glm::vec3 red{0.95f, 0.25f, 0.2f};
		const glm::vec3 white{1.0f, 1.0f, 1.0f};
		// All regions share one rigid root transform. Solid-color textures provide
		// per-region colors because the renderer uses one objectColor for all meshes.
		auto target = AddMeshObject(targetName.c_str(),
			MakeTargetRegionMesh(middleRadius, targetRadius_, true), white, pos);
		target->PushMesh(MakeTargetRegionMesh(innerRadius, middleRadius, false));
		target->PushMesh(MakeTargetRegionMesh(0.0f, innerRadius, false));
		auto configureRegion = [&](size_t index, const glm::vec3& color) {
			auto& mesh = target->meshes[index];
			mesh->SetColor(glm::vec4(color, 1.0f));
			mesh->loadTexture(MakeSolidColorImage(color), fe::TextureScaling::Nearest);
		};
		configureRegion(0, red);
		configureRegion(1, white);
		configureRegion(2, red);
		// SetSegment scales a unit cube, so the base mesh must also be unit-sized.
		auto rod = AddCube("TargetRod", {0.30f, 0.18f, 0.08f}, 1.0f,
			(pos + railPoint) * 0.5f);
		auto hanger = AddCube("TargetHanger", {0.16f, 0.18f, 0.20f}, 1.0f, railPoint);
		hanger->SetScale(glm::vec3(0.24f, 0.12f, 0.24f));
		SetSegment(rod.get(), railPoint, pos + glm::vec3(0.0f, targetRadius_, 0.0f), 0.05f);

		TargetState state;
		state.object = target;
		state.id = targetId;
		state.zones[0] = TargetZoneInfo{TargetZone::OuterRing, middleRadius, targetRadius_, 0};
		state.zones[1] = TargetZoneInfo{TargetZone::MiddleRing, innerRadius, middleRadius, 1};
		state.zones[2] = TargetZoneInfo{TargetZone::InnerCircle, 0.0f, innerRadius, 2};
		state.prevPos = pos;
		state.prevOrientation = target->state.orientation;
		state.velocity = glm::vec3(direction * targetRailSpeed_, 0.0f, 0.0f);
		state.attachedToRod = true;

		RangeCarriage carriage;
		carriage.rod = rod;
		carriage.hanger = hanger;
		carriage.id = targetId;
		carriage.lane = laneIndex;
		carriage.x = entryX;
		carriage.railY = lane.railY;
		carriage.targetY = lane.targetY;
		carriage.z = lane.z;
		carriage.direction = direction;
		carriage.exitX = exitX;
		rangeCarriages_.push_back(std::move(carriage));
		targets_.push_back(std::move(state));
	}

	void UpdateRangeCarriages(float dt)
	{
		for (auto& carriage : rangeCarriages_)
		{
			if (!carriage.active)
				continue;
			carriage.x += carriage.direction * targetRailSpeed_ * dt;
			const glm::vec3 railPoint(carriage.x, carriage.railY, carriage.z);
			if (carriage.hanger)
				carriage.hanger->SetPosition(railPoint);
			if (carriage.rod)
			{
				glm::vec3 rodBottom(carriage.x, carriage.targetY + targetRadius_, carriage.z);
				for (auto& target : targets_)
				{
					if (target.id != carriage.id || !target.object || !target.attachedToRod)
						continue;
					// Constrain the target to the carriage and use its actual transform
					// for the lower endpoint, keeping the connecting rod vertical.
					target.object->SetPosition(glm::vec3(carriage.x, carriage.targetY, carriage.z));
					rodBottom = target.object->state.position + glm::vec3(0.0f, targetRadius_, 0.0f);
					break;
				}
				carriage.rod->visible = true;
				SetSegment(carriage.rod.get(), railPoint, rodBottom, 0.05f);
			}

			const bool reachedExit = carriage.direction > 0.0f
				? carriage.x >= carriage.exitX - 0.25f
				: carriage.x <= carriage.exitX + 0.25f;
			if (!reachedExit)
				continue;

			// The carriage and its rod disappear inside the exit box. A detached
			// target is independent and continues falling/fading on its own.
			carriage.active = false;
			if (carriage.rod)
				carriage.rod->visible = false;
			if (carriage.hanger)
				carriage.hanger->visible = false;
			for (auto& target : targets_)
			{
				if (target.id != carriage.id || !target.object || !target.attachedToRod)
					continue;
				target.reachedExit = true;
				target.fading = true;
				target.falling = true;
				target.fadeRemaining = 0.0f;
				target.alpha = 0.0f;
				target.object->visible = false;
			}
		}
	}

	void UpdateProjectilesAndTargets(float dt)
	{
		dt = std::max(0.0f, dt);
		targetSpawnTimer_ -= dt;
		if (targetSpawnTimer_ <= 0.0f)
		{
			SpawnTarget();
			targetSpawnTimer_ = 1.2f;
		}
		const glm::vec3 gravity(0.0f, -gravityStrength_, 0.0f);

		// Save the previous target transform for swept collision tests. Attached
		// targets follow their carriage; released targets become ballistic.
		for (auto& target : targets_)
		{
			if (!target.object)
				continue;
			target.prevPos = target.object->state.position;
			target.prevOrientation = target.object->state.orientation;
			if (target.attachedToRod)
			{
				target.object->SetPosition(target.prevPos + target.velocity * dt);
			}
			else
			{
				target.velocity += gravity * dt;
				if (target.fading)
				{
					target.falling = true;
					target.fadeRemaining = std::max(0.0f, target.fadeRemaining - dt);
					target.alpha = fadeDuration_ > 0.0f ? target.fadeRemaining / fadeDuration_ : 0.0f;
				}
				target.object->SetPosition(target.prevPos + target.velocity * dt);
				target.object->SetOrientation(IntegrateOrientation(
					target.prevOrientation, target.angularVelocity, dt));
			}
			SetObjectAlpha(*target.object, target.alpha);
		}
		UpdateRangeCarriages(dt);

		// Fly unattached arrows, or keep attached arrows in the target's local frame.
		for (auto& arrow : arrows_)
		{
			if (!arrow.object)
				continue;
			if (arrow.stuck)
			{
				TargetState* target = nullptr;
				for (auto& candidate : targets_)
				{
					if (candidate.object && candidate.id == arrow.targetId)
					{
						target = &candidate;
						break;
					}
				}
				if (!target || (target->fading && target->fadeRemaining <= 0.0f))
				{
					arrow.stuck = false;
					arrow.targetId = 0;
					arrow.fading = true;
					arrow.fadeRemaining = 0.0f;
					arrow.alpha = 0.0f;
					SetObjectAlpha(*arrow.object, 0.0f);
					continue;
				}
				arrow.object->SetPosition(target->object->state.position
					+ target->object->state.orientation * arrow.attachmentLocalPos);
				arrow.object->SetOrientation(target->object->state.orientation
					* arrow.attachmentLocalOrientation);
				arrow.alpha = AdvanceFade(true, arrow.fadeRemaining, dt);
				arrow.prevPos = arrow.object->state.position;
				arrow.prevOrientation = arrow.object->state.orientation;
				SetObjectAlpha(*arrow.object, arrow.alpha);
				continue;
			}

			arrow.prevPos = arrow.object->state.position;
			arrow.prevOrientation = arrow.object->state.orientation;
			if (!arrow.fading)
			{
				arrow.life -= dt;
				if (arrow.life <= 0.0f)
					BeginFade(arrow.fading, arrow.fadeRemaining);
			}
			arrow.velocity += gravity * dt;
			arrow.object->SetPosition(arrow.prevPos + arrow.velocity * dt);
			// Point the arrow in its direction of travel so it flies tip-first.
			const float speed = glm::length(arrow.velocity);
			if (speed > 0.05f)
				arrow.object->SetOrientation(RotationFromTo(glm::vec3(0.0f, 0.0f, 1.0f), arrow.velocity / speed));
			if (arrow.fading)
				arrow.alpha = AdvanceFade(true, arrow.fadeRemaining, dt);
			SetObjectAlpha(*arrow.object, arrow.alpha);
		}

		// Test the arrow tip against the target mesh. The nearest hit wins when
		// several targets overlap during the same frame.
		for (auto& arrow : arrows_)
		{
			if (!arrow.object || arrow.stuck || (arrow.fading && arrow.fadeRemaining <= 0.0f))
				continue;
			TargetState* bestTarget = nullptr;
			float bestT = 1.1f;
			glm::vec3 bestLocal(0.0f);
			for (auto& target : targets_)
			{
				if (!target.object || (target.fading && target.fadeRemaining <= 0.0f))
					continue;
				float hitT = 0.0f;
				glm::vec3 hitLocal(0.0f);
				if (SweepArrowTarget(arrow, target, hitT, hitLocal) && hitT < bestT)
				{
					bestT = hitT;
					bestTarget = &target;
					bestLocal = hitLocal;
				}
			}
			if (bestTarget)
				AttachArrow(arrow, *bestTarget, bestLocal);
		}

		// Fully faded objects are removed only after their fade has completed.
		for (size_t i = 0; i < arrows_.size(); )
		{
			bool dead = !arrows_[i].object
				|| (arrows_[i].fading && arrows_[i].fadeRemaining <= 0.0f);
			if (!dead)
			{
				const glm::vec3 center = player ? player->state.position : glm::vec3(0.0f);
				if (glm::length(arrows_[i].object->state.position - center) > 60.0f)
					BeginFade(arrows_[i].fading, arrows_[i].fadeRemaining);
			}
			if (dead)
			{
				if (arrows_[i].object)
					scene->RemoveObject(arrows_[i].object);
				arrows_.erase(arrows_.begin() + static_cast<long long>(i));
			}
			else
				++i;
		}

		for (size_t i = 0; i < targets_.size(); )
		{
			bool dead = !targets_[i].object
				|| (targets_[i].fading && targets_[i].fadeRemaining <= 0.0f);
			if (!dead)
			{
				const glm::vec3 p = targets_[i].object->state.position;
				if (std::abs(p.x - rangeCenter_.x) > 10.0f || p.y < -5.0f)
				{
					targets_[i].fading = true;
					targets_[i].falling = true;
					if (targets_[i].fadeRemaining <= 0.0f)
						targets_[i].fadeRemaining = fadeDuration_;
				}
			}
			if (dead)
			{
				if (targets_[i].object)
					scene->RemoveObject(targets_[i].object);
				targets_.erase(targets_.begin() + static_cast<long long>(i));
			}
			else
				++i;
		}

		for (size_t i = 0; i < rangeCarriages_.size(); )
		{
			if (rangeCarriages_[i].active)
			{
				++i;
				continue;
			}
			if (rangeCarriages_[i].rod)
				scene->RemoveObject(rangeCarriages_[i].rod);
			if (rangeCarriages_[i].hanger)
				scene->RemoveObject(rangeCarriages_[i].hanger);
			rangeCarriages_.erase(rangeCarriages_.begin() + static_cast<long long>(i));
		}
	}

	void GrabObject(const std::shared_ptr<fe::Object> &object, int handIndex,
		const glm::vec3 &handPos, const glm::quat &handRot, bool byLaser = false)
	{
		if (!object)
			return;
		const glm::quat inverse = glm::inverse(handRot);
		grabbed_ = object;
		grabbedHand_ = handIndex;
		grabOffset_ = inverse * (object->state.position - handPos);
		grabRotation_ = inverse * object->state.orientation;
		grabWasStatic_ = object->isStatic;
		object->isStatic = true;
		GetOpenXR().TriggerHaptic(XRHand(static_cast<size_t>(handIndex)), 0.8f, 0.1f);
	}

	void ReleaseGrabbedObject()
	{
		if (!grabbed_)
			return;
		if (grabbed_->physicsObject)
		{
			grabbed_->physicsObject->SetPosition(grabbed_->state.position);
			grabbed_->physicsObject->SetRotation(grabbed_->state.orientation);
			const size_t i = static_cast<size_t>(grabbedHand_);
			glm::vec3 throwVelocity = hands_[i].velocity * 2.5f;
			const float speed = glm::length(throwVelocity);
			if (speed > 45.0f)
				throwVelocity = throwVelocity / speed * 45.0f;
			glm::vec3 spin = hands_[i].angularVelocity;
			const float spinLength = glm::length(spin);
			if (spinLength > 30.0f)
				spin = spin / spinLength * 30.0f;
			grabbed_->physicsObject->SetLinearVelocity(throwVelocity);
			grabbed_->physicsObject->SetAngularVelocity(spin);
		}
		grabbed_->isStatic = grabWasStatic_;
		grabbed_.reset();
		grabbedHand_ = -1;
	}

	void CreatePlayer()
	{
		player = std::make_shared<fe::Character>();
		scene->AddObject(player);
		player->state.position = playerSpawn;
		// Floating: no terrain and no physics character, so gravity never
		// pulls the player down and the camera stays put inside the tunnel.
		player->gravityEnabled = false;
		player->moveSpeed = walkSpeed;
		ApplyVREyeHeight();
		SyncCameraToPlayer();
	}

	void ApplyVREyeHeight()
	{
		const float centerOffset = player && player->physicsCharacter
			? player->physicsCharacter->GetCenterOffset()
			: playerHeight * 0.5f;
		positionOffset.y = playerHeight - centerOffset;
	}

	void UpdateLoadedChunks()
	{
		const glm::vec3 position = camera->GetPos();
		playerCenter_ = {
			static_cast<int>(std::floor(position.x / static_cast<float>(Chunk::WIDTH))),
			static_cast<int>(std::floor(position.z / static_cast<float>(Chunk::DEPTH)))};
		const int distance = chunkLoadDistance + chunkOutgenDistance;
		chunkManager->LoadChunksInsideRange(playerCenter_, distance,
			glm::normalize(glm::vec2(camera->front.x, camera->front.z)));
		chunkManager->UnloadChunksOutsideRange(playerCenter_, distance);
	}

	void WalkingUpdate(fe::SDLWindow *window, float)
	{
		if (!player)
			return;
		player->moveSpeed = window->IsKeyDown(SDL_SCANCODE_LCTRL) ? sprintSpeed : walkSpeed;
		const std::pair<SDL_Scancode, fe::Direction> moves[] = {
			{SDL_SCANCODE_W, fe::Direction::Forwards}, {SDL_SCANCODE_S, fe::Direction::Backwards},
			{SDL_SCANCODE_A, fe::Direction::Left}, {SDL_SCANCODE_D, fe::Direction::Right}};
		for (const auto &move : moves)
			if (window->IsKeyDown(move.first))
				player->Move(move.second, camera.get());
	}

	void SyncCameraToPlayer()
	{
		if (!player)
			return;
		const float height = player->physicsCharacter ? player->physicsCharacter->GetHeight() : 1.5f;
		camera->SetPos(player->state.position + glm::vec3(0.0f, 0.4f * height, 0.0f));
	}

	void RespawnIfFell()
	{
		if (!player || !player->physicsCharacter)
			return;
		glm::vec3 position = player->physicsCharacter->GetPosition();
		if (position.y >= -5.0f)
			return;
		const int surface = chunkManager->GetSurfaceHeight(
			static_cast<int>(std::floor(position.x)), static_cast<int>(std::floor(position.z)));
		if (surface <= 0)
			return;
		position.y = static_cast<float>(surface) + 1.2f;
		player->physicsCharacter->SetPosition(position);
		player->physicsCharacter->SetLinearVelocity(glm::vec3(0.0f));
		player->state.position = position;
	}

	void OnDraw() override
	{
		fe::EditableGame::OnDraw();
#ifdef FE_HAS_VULKAN
		if (chunkBatcher_ && useVulkan)
		{
			chunkBatcher_->Update(camera->GetPos());
			chunkBatcher_->Draw();
		}
#endif
	}

	void ProcessInput()
	{
		SDL_Event event;
		auto *window = getWindow<fe::SDLWindow>();
		auto look = [&](float dx, float dy) {
			camera->yaw += dx * 0.1f;
			camera->pitch -= dy * 0.1f;
			camera->UpdateDirection();
			camera->pitch = std::clamp(camera->pitch, -89.0f, 89.0f);
		};

		while (window->PollSDLEvent(&event))
		{
			ImGui_ImplSDL3_ProcessEvent(&event);
			const bool uiCaptures = ImGui::GetIO().WantCaptureMouse;
			switch (event.type)
			{
			case SDL_EVENT_QUIT:
				window->PrepareClose();
				break;
			case SDL_EVENT_MOUSE_BUTTON_DOWN:
				if (event.button.which != SDL_TOUCH_MOUSEID && event.button.button == SDL_BUTTON_LEFT && !uiCaptures)
				{
					if (!window->IsCapturingMouse())
						window->StartMouseCapture();
					else
						FireDesktopArrow();
				}
				break;
			case SDL_EVENT_WINDOW_RESIZED:
			case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
				Redraw();
				break;
			case SDL_EVENT_MOUSE_MOTION:
				if (event.motion.which != SDL_TOUCH_MOUSEID && window->IsCapturingMouse())
					look(static_cast<float>(event.motion.xrel), static_cast<float>(event.motion.yrel));
				break;
			case SDL_EVENT_FINGER_DOWN:
				if (event.tfinger.fingerID == 0 && !uiCaptures && !window->IsCapturingMouse())
					window->StartMouseCapture();
				break;
			case SDL_EVENT_FINGER_MOTION:
				if (event.tfinger.fingerID == 0 && window->IsCapturingMouse())
					look(event.tfinger.dx * window->width, event.tfinger.dy * window->height);
				break;
			case SDL_EVENT_FINGER_UP:
				if (event.tfinger.fingerID == 0 && !uiCaptures)
					window->StopMouseCapture();
				break;
			case SDL_EVENT_KEY_DOWN:
				switch (event.key.key)
				{
				case SDLK_F11: window->ToggleFullscreen(); break;
				case SDLK_F3: this->ToggleDebugUI(); break;
				case SDLK_F2: window->StartMouseCapture(); break;
				case SDLK_F4: ToggleXR(); break;
				default: break;
				}
				break;
			default: break;
			}
		}
		// Original behaviour: release capture on ESC or when ImGui wants the
		// mouse, so panels stay usable.
		if (window->IsKeyDown(SDL_SCANCODE_ESCAPE) || ImGui::GetIO().WantCaptureMouse)
			window->StopMouseCapture();
	}

	void initUI() override {}

	void ToggleDebugUI() override { fe::XRGame::ToggleDebugUI(); }
	bool IsDebugUIVisible() const override { return fe::XRGame::IsDebugUIVisible(); }

	void drawUI() override
	{
		const bool showXR = IsInstanceValid();
		const bool hasHandModel = (handModels_[0] && handModels_[0]->IsLoaded()) || (handModels_[1] && handModels_[1]->IsLoaded());
		if (!showDebugUI && !showXR && !hasHandModel)
			return;
		BeginFrame();

		if (showXR)
			DrawXRUI();
		if (showDebugUI)
			DrawDebugUI();

		EndFrame();
	}

	void DrawXRUI()
	{
		const auto input = GetWorldInputState();
		auto &xr = GetOpenXR();
		ImGui::Begin("XR Controllers");

		const char *poseNames[4] = {"Left grip", "Left aim", "Right grip", "Right aim"};
		const glm::vec3 positions[4] = {
			input.leftGripPosition, input.leftAimPosition, input.rightGripPosition, input.rightAimPosition};
		const glm::quat rotations[4] = {
			input.leftGripOrientation, input.leftAimOrientation,
			input.rightGripOrientation, input.rightAimOrientation};
		const bool active[4] = {
			input.leftGripPoseActive, input.leftAimPoseActive,
			input.rightGripPoseActive, input.rightAimPoseActive};
		for (size_t i = 0; i < 4; ++i)
		{
			if (active[i])
				ImGui::Text("%s  x %.3f  y %.3f  z %.3f", poseNames[i], positions[i].x, positions[i].y, positions[i].z);
			else
				ImGui::TextDisabled("%s  (not tracked)", poseNames[i]);
		}
		ImGui::Separator();
		for (size_t i = 0; i < 4; ++i)
		{
			if (!active[i])
				continue;
			const glm::quat &q = rotations[i];
			ImGui::Text("%s rot  %.2f %.2f %.2f %.2f", poseNames[i], q.x, q.y, q.z, q.w);
		}
		ImGui::Separator();
		ImGui::Text("Buttons");
		const char *buttonNames[8] = {"X (left, spawn)", "Y (left)", "A (right)", "B (right)",
			"Left trigger", "Right trigger", "Left squeeze", "Right squeeze"};
		const bool buttons[8] = {
			xr.IsButtonHeld(fe::xr::OpenXR::Button::X), xr.IsButtonHeld(fe::xr::OpenXR::Button::Y),
			xr.IsButtonHeld(fe::xr::OpenXR::Button::A), xr.IsButtonHeld(fe::xr::OpenXR::Button::B),
			xr.IsButtonHeld(fe::xr::OpenXR::Button::LeftTrigger), xr.IsButtonHeld(fe::xr::OpenXR::Button::RightTrigger),
			xr.IsGripPressed(fe::xr::OpenXR::Hand::Left), xr.IsGripPressed(fe::xr::OpenXR::Hand::Right)};
		for (size_t i = 0; i < 8; ++i)
			if (buttons[i])
				ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "%s: DOWN", buttonNames[i]);
			else
				ImGui::TextDisabled("%s: up", buttonNames[i]);
		ImGui::Text("Holding: %s (%s)",
			grabbed_ ? grabbed_->name.c_str() : "none",
			grabbedHand_ < 0 ? "-"   : (grabbedHand_ == 0 ? "left" : "right"));
		ImGui::Text("Bow pull: %.2f / %.2f %s", bowPull_, bowMaxPull_, bowGrabbed_ ? "(grabbed)" : "");
		ImGui::Text("R pose grip:%d aim:%d  grip:%d trigger:%d",
			input.rightGripPoseActive ? 1 : 0,
			input.rightAimPoseActive ? 1 : 0,
			xr.IsGripPressed(fe::xr::OpenXR::Hand::Right) ? 1 : 0,
			xr.IsButtonHeld(fe::xr::OpenXR::Button::RightTrigger) ? 1 : 0);
		ImGui::Text("Targets: %zu  Arrows: %zu", targets_.size(), arrows_.size());
		ImGui::End();
	}

	void DrawDebugUI()
	{
		fe::EditableGame::DrawDebugUI();

		ImGui::Begin("SuperFlight");
		ImGui::Text("Gun inspection test fire: H = Desert Eagle slide");

		if (ImGui::CollapsingHeader("Terrain"))
		{
			ImGui::DragInt("Render Distance", &chunkLoadDistance);
			ImGui::DragInt("Physics Distance", &physicsDistance, 0.5f, 0, 20);
			ImGui::SliderInt("Terrain Pre-gen", &chunkOutgenDistance, 1, 10);
		}
		if (ImGui::CollapsingHeader("Player"))
		{
			ImGui::SliderFloat("VR Eye Height", &playerHeight, 1.0f, 2.2f, "%.2f m");
			ImGui::Text("VR origin offset: %.2f m", positionOffset.y);
		}
		if (ImGui::CollapsingHeader("Tunnel"))
		{
			if (ImGui::Checkbox("Enabled", &tunnelEnabled_))
			{
				if (tunnelEnabled_)
					CreateTunnel();
				else if (tunnel_)
					tunnel_->Despawn();
			}
			bool rebuild = false;
			rebuild |= ImGui::SliderFloat("Radius", &tunnelRadius_, 2.0f, 30.0f);
			if (ImGui::SliderInt("Chunks", &tunnelSegments_, 2, 16))
				rebuild = true;
			if (ImGui::SliderFloat("Flow Speed", &tunnelFlowSpeed_, 0.0f, 40.0f) && tunnel_)
				tunnel_->GetSettings().flowSpeed = tunnelFlowSpeed_;
			if (rebuild)
				RebuildTunnel();
			if (tunnel_ && tunnel_->IsSpawned())
				ImGui::Text("Chunks live: %d  time: %.1fs", tunnel_->GetChunkCount(), tunnel_->GetElapsedTime());
		}
		ImGui::End();
	}

private:
	struct RangeLane
	{
		float z = 0.0f;
		float targetY = 0.0f;
		float railY = 0.0f;
	};

	struct RangeCarriage
	{
		std::shared_ptr<fe::Object> rod;
		std::shared_ptr<fe::Object> hanger;
		size_t id = 0;
		size_t lane = 0;
		float x = 0.0f;
		float railY = 0.0f;
		float targetY = 0.0f;
		float z = 0.0f;
		float direction = 1.0f;
		float exitX = 0.0f;
		bool active = true;
	};

	void InitSoundEffects()
	{
		const bool drawLoaded = audio_.loadFile("bow_draw", "Sounds/bow_draw.mp3");
		const bool releaseLoaded = audio_.loadFile("bow_release", "Sounds/bow_release.mp3");
		const bool impactLoaded = audio_.loadFile("arrow_impact", "Sounds/arrow_impact.mp3");
		if (!drawLoaded)
			fe::LogWarning("SuperShot: failed to load Sounds/bow_draw.mp3");
		if (!releaseLoaded)
			fe::LogWarning("SuperShot: failed to load Sounds/bow_release.mp3");
		if (!impactLoaded)
			fe::LogWarning("SuperShot: failed to load Sounds/arrow_impact.mp3");
		if (drawLoaded)
			audio_.setLooping("bow_draw", false); // one-shot stretch sound per draw
	}

	void StartBowDrawSound()
	{
		if (bowDrawSoundPlaying_)
			return;
		bowDrawSoundPlaying_ = audio_.play("bow_draw", fe::Random::NextFloat(0.9f, 1.1f));
	}

	void StopBowDrawSound()
	{
		audio_.stop("bow_draw");
		bowDrawSoundPlaying_ = false;
	}

	fe::xr::OpenXR::InputState GetWorldInputState() const
	{
		const glm::vec3 origin = player ? player->state.position : glm::vec3(0.0f);
		const glm::quat rotation = glm::angleAxis(playerYaw, glm::vec3(0.0f, 1.0f, 0.0f));
		return GetOpenXR().GetWorldInputState(origin + positionOffset, rotation);
	}

		// The debug UI visibility is now managed by the engine (XRGame::showDebugUI).
		// No per-game copy is maintained; ToggleDebugUI/IsDebugUIVisible delegate
	std::unique_ptr<HandModel> handModels_[2];
		// to the engine, and drawUI checks the engine's state.
	float handGrip_ = 0.0f;
	float handScale_ = 0.1f;
	glm::vec3 handPosition_{0.0f, 32.0f, 8.4f};

	struct HandRig
	{
		std::shared_ptr<fe::Object> cube;
		float scale = 1.0f;
		bool touching = false;
		glm::vec3 prevPos{0.0f};
		glm::quat prevRot{1.0f, 0.0f, 0.0f, 0.0f};
		bool hasPrev = false;
		glm::vec3 velocity{0.0f};
		glm::vec3 angularVelocity{0.0f};
	};

	struct TablePart
	{
		std::shared_ptr<fe::Object> object;
		glm::vec3 offset{0.0f};
	};

	std::vector<TablePart> tableParts_;
	float tableFloorY_ = -1.0f;
	static constexpr float tableTopSurfaceY = 0.84f + 0.12f;
	bool desertTestKeyWasDown_ = false;

	const glm::vec3 playerSpawn{0.0f, 33.0f, 10.0f};

	float walkSpeed = 25.0f;
	float sprintSpeed = 40.0f;

	std::unique_ptr<ChunkManager> chunkManager = std::make_unique<ChunkManager>(4);
	std::unique_ptr<fe::TunnelGenerator> tunnel_;
	bool tunnelEnabled_ = false;
	float tunnelRadius_ = 8.0f;
	int tunnelSegments_ = 4;
	float tunnelFlowSpeed_ = 8.0f;
#ifdef FE_HAS_VULKAN
	std::unique_ptr<ChunkBatcher> chunkBatcher_;
#endif
	glm::ivec2 playerCenter_{0, 0};
	int chunkLoadDistance = 8;
	int chunkOutgenDistance = 1;
	int physicsDistance = 2;

	HandRig hands_[2];
	std::vector<std::shared_ptr<fe::Object>> handJointCubes_;
	std::vector<std::shared_ptr<fe::Object>> grabbable_;
	float ballRadius_ = 0.25f;
	std::shared_ptr<fe::Object> grabbed_;
	int grabbedHand_ = -1;
	glm::vec3 grabOffset_{0.0f};
	glm::quat grabRotation_{1.0f, 0.0f, 0.0f, 0.0f};
	bool grabWasStatic_ = false;

	// Inspection gun rig
	std::array<std::shared_ptr<fe::Object>, 2> inspectionGuns_{};
	std::array<fe::Object*, 2> inspectionGunSlides_{};
	std::array<glm::vec3, 2> inspectionGunSlideRest_{};
	std::array<float, 2> inspectionGunSlideTravel_{};
	std::array<float, 2> inspectionGunSlideTimers_{};
	float inspectionSlideDuration_ = 0.14f;

	// Bow and arrow rig
	fe::Audio audio_;
	bool bowDrawSoundPlaying_ = false;
	std::shared_ptr<fe::Object> bowRod_;
	std::shared_ptr<fe::Object> bowArrow_;
	fe::Object* bowGrip_ = nullptr;
	std::array<fe::Object*, 4> bowLimbParts_{};
	std::array<fe::Object*, 2> bowStringParts_{};
	bool bowGrabbed_ = false;
	bool bowRightGripWasDown_ = false;
	float bowPull_ = 0.0f;
	float bowGrabPullOffset_ = 0.0f;
	float bowMaxPull_ = 0.35f;
	float bowMinPullToFire_ = 0.06f;
	float bowGrabRadius_ = 0.30f;
	float bowRodLength_ = 0.55f;
	float bowHapticStep_ = 0.035f; // pull distance (m) between right-hand haptic thuds
	int bowHapticLastStep_ = 0;
	float arrowRadius_ = 0.012f;
	float arrowLength_ = 0.35f;
	float arrowMaxSpeed_ = 65.0f;
	float arrowLifeSeconds_ = 8.0f;
	float fadeDuration_ = 1.5f;
	float gravityStrength_ = 20.0f;
	float arrowMass_ = 0.15f;
	float targetMass_ = 1.0f;
	float momentumTransfer_ = 0.85f;
	float targetRadius_ = 0.22f * 1.33f;
	float targetThickness_ = 0.08f * 1.33f;
	size_t nextTargetId_ = 1;

	bool rangeCreated_ = false;
	float rangeGroundY_ = 0.0f;
	glm::vec3 rangeCenter_{0.0f};
	// Keep the boxes unchanged while shortening the center-to-center span by 30%.
	static constexpr float rangeBoxCenterOffset_ = 7.5f * 0.70f;
	static constexpr float rangeBoxHalfWidth_ = 0.70f;
	// A 150% increase means the original spacing plus 150% of itself.
	static constexpr float targetLaneSpacing_ = 0.9f * 2.50f;
	std::array<RangeLane, 5> rangeLanes_{};
	std::vector<RangeCarriage> rangeCarriages_;
	float targetRailSpeed_ = 2.5f;

	struct ArrowShot {
		std::shared_ptr<fe::Object> object;
		glm::vec3 prevPos{0.0f};
		glm::quat prevOrientation{1.0f, 0.0f, 0.0f, 0.0f};
		glm::vec3 velocity{0.0f};
		float life = 0.0f;
		float fadeRemaining = 0.0f;
		float alpha = 1.0f;
		bool fading = false;
		bool stuck = false;
		size_t targetId = 0;
		glm::vec3 attachmentLocalPos{0.0f};
		glm::quat attachmentLocalOrientation{1.0f, 0.0f, 0.0f, 0.0f};
	};
	struct TargetState {
		std::shared_ptr<fe::Object> object;
		size_t id = 0;
		// Reserved for later per-zone hit registration and scoring.
		std::array<TargetZoneInfo, 3> zones{};
		glm::vec3 prevPos{0.0f};
		glm::quat prevOrientation{1.0f, 0.0f, 0.0f, 0.0f};
		glm::vec3 velocity{0.0f};
		glm::vec3 angularVelocity{0.0f};
		float fadeRemaining = 0.0f;
		float alpha = 1.0f;
		bool falling = false;
		bool fading = false;
		bool attachedToRod = true;
		bool reachedExit = false;
	};
	std::vector<ArrowShot> arrows_;
	std::vector<TargetState> targets_;
	float targetSpawnTimer_ = 0.5f;
};
