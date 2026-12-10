#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <EditableGame.hpp>
#include <Object.hpp>
#include <Character.hpp>
#include <Primitives.hpp>
#include <components/TunnelGenerator.hpp>
#include <xr/OpenXR.hpp>

#include "ChunkManager.hpp"
#include "HandModel.hpp"
#ifdef FE_HAS_VULKAN
#include "ChunkMesher.hpp"
#include "ChunkBatcher.hpp"
#endif

class SuperFlight : public fe::EditableGame
{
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
		LoadHandModel();
		// Only grab the mouse for the desktop view; XR keeps its own pose.
		// On the web, relative mouse mode (pointer lock) is unavailable and
		// re-enters SDL's pointer handlers, so the cursor stays visible and
		// drives look through motion deltas instead.
		if (!IsInstanceValid())
		{
			desktopMouseLook_ = true;
#ifndef __EMSCRIPTEN__
			window->StartMouseCapture();
#endif
		}
	}

	void Step() override
	{
		ProcessInput();
		const float dt = static_cast<float>(fpsCounter.deltaTime);
		auto *window = getWindow<fe::SDLWindow>();

		WalkingUpdate(window, dt);

		const bool spawnBallDown = window->IsKeyDown(SDL_SCANCODE_B);
		if (spawnBallDown && !ballKeyWasDown_)
			CreateBall();
		ballKeyWasDown_ = spawnBallDown;

		UpdateLoadedChunks();
		chunkManager->UpdatePausedState(playerCenter_, glm::normalize(glm::vec2(camera->front.x, camera->front.z)));
		chunkManager->Update(1, GetPhysicsFactory(), scene.get(), playerCenter_, chunkLoadDistance, physicsDistance);
		UpdateTablePlacement();
		Update();


		HandleXRInputs();
		UpdateControllerCubes(dt);

		RespawnIfFell();
		ApplyVREyeHeight();
		SyncCameraToPlayer();
		UpdateTunnel(dt);
		Redraw();
	}

	void UpdateXR(float dt) override
	{
		UpdateLoadedChunks();
		chunkManager->UpdatePausedState(playerCenter_, glm::normalize(glm::vec2(camera->front.x, camera->front.z)));
		chunkManager->Update(1, GetPhysicsFactory(), scene.get(), playerCenter_, chunkLoadDistance, physicsDistance);
		UpdateTablePlacement();

		HandleXRInputs();
		UpdateControllerCubes(dt);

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
		CreateThrowingLane();
		CreateTunnel();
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
		for (int i = 0; i < 2; ++i)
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

	std::shared_ptr<fe::Object> AddSphere(const char *name, glm::vec3 color, glm::vec3 position)
	{
		auto object = std::make_shared<fe::Object>(fe::Primitives::GenerateSphere(ballRadius_, 24, 16));
		object->name = name;
		object->color = color;
		object->state.position = position;
		object->isStatic = false;
		if (auto *physics = GetPhysicsFactory())
		{
			auto body = physics->CreateSphereObject(ballRadius_, true);
			if (body)
			{
				body->SetPosition(position);
				body->SetLinearVelocity(glm::vec3(0.0f));
				body->SetAngularVelocity(glm::vec3(0.0f));
			}
			object->SetPhysicsObject(std::move(body));
		}
		scene->AddObject(object);
		return object;
	}

	void CreateThrowingLane()
	{
		const glm::vec3 base(0.0f, 0.0f, -24.0f);
		struct Part { const char *name; glm::vec3 color; glm::vec3 size; glm::vec3 offset; };
		const Part parts[] = {
			{"ThrowingLaneFloor", {0.38f, 0.40f, 0.43f}, {15.0f, 0.2f, 80.0f}, {0.0f, 30.1f, 0.10f}},
			{"ThrowingLaneLeftWall", {0.26f, 0.30f, 0.34f}, {0.2f, 0.8f, 80.0f}, {-7.4f, 30.4f, 0.0f}},
			{"ThrowingLaneRightWall", {0.26f, 0.30f, 0.34f}, {0.2f, 0.8f, 80.0f}, {7.4f, 30.4f, 0.0f}},
		};
		for (const auto &part : parts)
		{
			AddSolidBox(part.name, part.color, part.size, base + part.offset);
		}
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

	void CreateTable()
	{
		if (!tableParts_.empty())
			return;

		const glm::vec3 topSize(1.6f, 0.12f, 0.9f);
		const float legHeight = 0.84f;
		const float legSize = 0.1f;
		const glm::vec3 topOffset(0.0f, legHeight + topSize.y * 0.5f, 0.0f);

		auto addPart = [&](const char *name, glm::vec3 color, glm::vec3 size, glm::vec3 offset) {
			auto object = AddSolidBox(name, color, size, glm::vec3(0.0f));
			tableParts_.push_back({object, offset});
		};

		addPart("TableTop", {0.55f, 0.38f, 0.22f}, topSize, topOffset);
		const float legX[2] = {-0.65f, 0.65f};
		const float legZ[2] = {-0.32f, 0.32f};
		for (float x : legX)
			for (float z : legZ)
				addPart("TableLeg", {0.35f, 0.24f, 0.14f},
					glm::vec3(legSize, legHeight, legSize),
					glm::vec3(x, legHeight * 0.5f, z));

		bowl_ = CreateBowl();
		scene->AddObject(bowl_);
	}

	void PlaceTable(float floorY)
	{
		CreateTable();

		const glm::vec3 base(0.0f, floorY, 8.4f);
		for (auto &part : tableParts_)
		{
			const glm::vec3 position = base + part.offset;
			part.object->SetPosition(position);
			if (part.object->physicsObject)
				part.object->physicsObject->SetPosition(position);
		}

		// Small bowl sits on the tabletop, slightly to the side of the debug hand.
		bowlCenter_ = base + glm::vec3(0.45f, tableTopSurfaceY, 0.0f);
		if (bowl_)
		{
			bowl_->SetPosition(bowlCenter_);
			if (bowl_->physicsObject)
				bowl_->physicsObject->SetPosition(bowlCenter_);
		}
		tableFloorY_ = floorY;
	}

	void UpdateTablePlacement()
	{
		const int surface = std::max({
			chunkManager->GetSurfaceHeight(-1, 8),
			chunkManager->GetSurfaceHeight(0, 8),
			chunkManager->GetSurfaceHeight(-1, 9),
			chunkManager->GetSurfaceHeight(0, 9)});
		if (surface <= 0)
			return;

		const float floorY = static_cast<float>(surface);
		if (!tableParts_.empty() && glm::abs(floorY - tableFloorY_) < 0.01f)
			return;

		PlaceTable(floorY);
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
			hands_[i].cube->visible = active[i];
		}
	}
	
	std::shared_ptr<fe::Object> SpawnBallInBowl(const char *name, glm::vec3 color)
	{
		// Spawn just above the bowl floor, with a small spiral offset so repeated
		// presses do not stack balls at exactly the same position.
		const float angle = static_cast<float>(ballsSpawned_++) * 2.39996f;
		const glm::vec3 jitter(std::cos(angle) * 0.09f, 0.0f, std::sin(angle) * 0.09f);
		const glm::vec3 position = bowlCenter_ + glm::vec3(0.0f, 0.05f + ballRadius_ + 0.08f, 0.0f) + jitter;
		auto sphere = AddSphere(name, color, position);
		grabbable_.push_back(sphere);
		return sphere;
	}

	void CreateBall()
	{
		ball_ = SpawnBallInBowl("XRBall", {0.95f, 0.85f, 0.2f});
	}

	void HandleXRInputs()
	{
		auto &xr = GetOpenXR();
		if (xr.ConsumeButtonPress(fe::xr::OpenXR::Button::X))
			SpawnSphere();

		// A on the right controller jumps, same as Space on desktop.
		if (player && xr.IsButtonHeld(fe::xr::OpenXR::Button::A))
			player->Move(fe::Direction::Up, camera.get());
	}

	void SpawnSphere()
	{
		SpawnBallInBowl("XRSphere", {0.3f, 0.85f, 0.45f});
		GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.5f, 0.08f);
	}

	static fe::xr::OpenXR::Hand XRHand(size_t index)
	{
		return index == 0 ? fe::xr::OpenXR::Hand::Left : fe::xr::OpenXR::Hand::Right;
	}

	void UpdateControllerCubes(float dt)
	{
		const auto input = GetWorldInputState();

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
				if (!object)
					continue;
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
			hand.cube->visible = poseActive[i] && !followsModel;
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
					xr.TriggerHaptic(XRHand(i), 0.7f, 0.08f);
			}
			else if (!hit)
			{
				hand.scale = std::max(hand.scale - 0.5f * dt, 1.0f);
			}
			hand.touching = hit;
			hand.cube->SetScale(glm::vec3(hand.scale));
		}

		// Pointer ray from the right controller aim pose (used for laser + distance grab).
		laserActive_ = false;
		laserHit_ = false;
		laserHitObject_.reset();
		const bool useAim = input.rightAimPoseActive;
		const glm::vec3 aimPos = useAim ? input.rightAimPosition : gripPos[1];
		const glm::quat aimRot = useAim ? input.rightAimOrientation : gripRot[1];
		if (useAim || poseActive[1]) {
			laserActive_ = true;
			laserOrigin_ = aimPos;
			laserDir_ = glm::normalize(aimRot * glm::vec3(0.0f, 0.0f, -1.0f));
			float closest = laserMaxDistance_;
			for (const auto& object : grabbable_) {
				if (!object) continue;
				const glm::vec3 oc = laserOrigin_ - object->state.position;
				const float radius = ballRadius_ * object->state.scale.x;
				const float b = glm::dot(oc, laserDir_);
				const float c = glm::dot(oc, oc) - radius * radius;
				const float h = b * b - c;
				if (h < 0.0f) continue;
				const float t = -b - std::sqrt(h);
				if (t >= 0.0f && t < closest) {
					closest = t;
					laserHit_ = true;
					laserHitObject_ = object;
				}
			}
			// Haptic feedback when laser first hits an object.
			if (laserHit_ && !laserHitPrev_) {
				GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.5f, 0.1f);
			}
			laserHitPrev_ = laserHit_;
			laserEnd_ = laserOrigin_ + laserDir_ * closest;
		} else {
			laserHitPrev_ = false;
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
			handRoot->visible = active;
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

		if (grabbed_)
		{
			const size_t i = static_cast<size_t>(grabbedHand_);
			if (!gripDown[i] || !poseActive[i])
				ReleaseGrabbedObject();
			else
			{
				// When grabbed via laser, keep the object at the hit distance along the ray.
				const glm::vec3 holdPos = (grabbedByLaser_ && laserActive_)
					? (laserOrigin_ + laserDir_ * grabLaserDistance_)
					: gripPos[i];
				const glm::quat holdRot = (grabbedByLaser_ && laserActive_) ? aimRot : gripRot[i];
				const glm::vec3 position = holdPos + holdRot * grabOffset_;
				const glm::quat rotation = holdRot * grabRotation_;
				grabbed_->SetPosition(position);
				grabbed_->SetOrientation(rotation);
				if (grabbed_->physicsObject)
				{
					grabbed_->physicsObject->SetPosition(position);
					grabbed_->physicsObject->SetRotation(rotation);
				}
			}
			return;
		}

		for (size_t i = 0; i < 2; ++i)
			if (gripDown[i] && poseActive[i]) {
				std::shared_ptr<fe::Object> object = findTouched(gripPos[i], hands_[i].scale);
				bool byLaser = false;
				if (!object && i == 1 && laserHit_ && laserHitObject_) {
					object = laserHitObject_;
					byLaser = true;
				}
				if (object)
				{
					GrabObject(object, static_cast<int>(i), byLaser ? (laserOrigin_ + laserDir_ * grabLaserDistance_) : gripPos[i],
						byLaser ? aimRot : gripRot[i], byLaser);
					break;
				}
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
		grabbedByLaser_ = byLaser;
		grabLaserDistance_ = glm::clamp(glm::length(object->state.position - laserOrigin_), 0.2f, laserMaxDistance_);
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
		grabbedByLaser_ = false;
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
		player->gravityEnabled = true;
		player->jumpSpeed = 7.07f;
		player->moveSpeed = walkSpeed;
		if (auto *physics = GetPhysicsFactory())
		{
			if (auto body = physics->CreateCharacter(1.875f, 0.3f, player->state.position, false))
			{
				player->SetPhysicsCharacter(std::move(body));
				player->physicsCharacter->SetPosition(player->state.position);
				player->physicsCharacter->SetJumpSpeed(player->jumpSpeed);
			}
		}
		UpdateLoadedChunks();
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
			{SDL_SCANCODE_A, fe::Direction::Left}, {SDL_SCANCODE_D, fe::Direction::Right},
			{SDL_SCANCODE_SPACE, fe::Direction::Up}, {SDL_SCANCODE_LSHIFT, fe::Direction::Down}};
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
		// Render a pointer/laser line from the right controller aim pose.
		if (laserActive_ && renderDevice && camera) {
			const glm::vec4 color = laserHit_ ? glm::vec4(0.2f, 1.0f, 0.4f, 1.0f) : glm::vec4(1.0f, 0.3f, 0.2f, 1.0f);
			const float verts[] = {
				laserOrigin_.x, laserOrigin_.y, laserOrigin_.z, color.r, color.g, color.b, color.a,
				laserEnd_.x,    laserEnd_.y,    laserEnd_.z,    color.r, color.g, color.b, color.a,
			};
			renderDevice->DrawDebugLines(verts, 2, camera->GetViewMatrix(), camera->GetProjectionMatrix());
		}
	}

	void ProcessInput()
	{
		SDL_Event event;
		auto *window = getWindow<fe::SDLWindow>();
		auto look = [&](float dx, float dy) {
			camera->yaw += dx * 0.1f;
			// Clamp before rebuilding the direction, otherwise the front/up
			// vectors are built from the out-of-range pitch.
			camera->pitch = std::clamp(camera->pitch - dy * 0.1f, -89.0f, 89.0f);
			camera->yaw = std::remainder(camera->yaw, 360.0f);
			camera->UpdateDirection();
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
					desktopMouseLook_ = true;
#ifndef __EMSCRIPTEN__
					if (!window->IsCapturingMouse())
						window->StartMouseCapture();
#endif
				}
				break;
			case SDL_EVENT_WINDOW_RESIZED:
			case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
				Redraw();
				break;
			case SDL_EVENT_MOUSE_MOTION:
			{
#ifdef __EMSCRIPTEN__
				// Web has no relative mouse mode, so the visible cursor drives
				// look. ImGui still captures it over panels so the UI works.
				const bool shouldLook = desktopMouseLook_ && !uiCaptures && !IsInstanceValid();
#else
				const bool shouldLook = window->IsCapturingMouse();
#endif
				if (event.motion.which != SDL_TOUCH_MOUSEID && shouldLook)
					look(static_cast<float>(event.motion.xrel), static_cast<float>(event.motion.yrel));
				break;
			}
			case SDL_EVENT_FINGER_DOWN:
#ifndef __EMSCRIPTEN__
				if (event.tfinger.fingerID == 0 && !uiCaptures && !window->IsCapturingMouse())
					window->StartMouseCapture();
#endif
				break;
			case SDL_EVENT_FINGER_MOTION:
				if (event.tfinger.fingerID == 0 && window->IsCapturingMouse())
					look(event.tfinger.dx * window->width, event.tfinger.dy * window->height);
				break;
			case SDL_EVENT_FINGER_UP:
#ifndef __EMSCRIPTEN__
				if (event.tfinger.fingerID == 0 && !uiCaptures)
					window->StopMouseCapture();
#endif
				break;
			case SDL_EVENT_KEY_DOWN:
				switch (event.key.key)
				{
				case SDLK_F11: window->ToggleFullscreen(); break;
				case SDLK_F3: showDebugUI = !showDebugUI; break;
#ifndef __EMSCRIPTEN__
				case SDLK_F2:
					desktopMouseLook_ = true;
					window->StartMouseCapture();
					break;
				case SDLK_ESCAPE:
					// Release the cursor so the debug UI can be used; click the
					// scene or press F2 to grab it again.
					desktopMouseLook_ = false;
					window->StopMouseCapture();
					break;
#endif
				case SDLK_F4: ToggleXR(); break;
				default: break;
				}
				break;
			default: break;
			}
		}
		// Desktop mouselook is intentionally kept captured. ImGui derives
		// WantCaptureMouse from the frozen relative-mode cursor position, so
		// honouring it here would drop capture (and silently kill mouselook)
		// whenever that stale position happened to sit over a panel such as
		// the always-open "Hand Grip" window. ESC frees the cursor instead.
#ifndef __EMSCRIPTEN__
		if (IsInstanceValid())
			return;

		if (window->IsKeyDown(SDL_SCANCODE_ESCAPE))
		{
			desktopMouseLook_ = false;
			window->StopMouseCapture();
		}
		else if (desktopMouseLook_)
		{
			// Re-assert on demand: SDL drops relative mode when the window
			// loses focus, and the initial grab can fail when the window is
			// not focused yet at startup. Only grab while focused so the
			// hidden cursor does not leak over other applications.
			SDL_Window *sdlWindow = window->GetWindow();
			const bool focused = sdlWindow && (SDL_GetWindowFlags(sdlWindow) & SDL_WINDOW_INPUT_FOCUS);
			if (focused && !SDL_GetWindowRelativeMouseMode(sdlWindow))
				window->StartMouseCapture();
			else if (!focused && window->IsCapturingMouse())
				window->StopMouseCapture();
		}
#endif
	}

	void initUI() override {}

	void ToggleDebugUI() override { showDebugUI = !showDebugUI; }
	bool IsDebugUIVisible() const override { return showDebugUI; }

	void drawUI() override
	{
		const bool showXR = IsInstanceValid();
		const bool hasHandModel = (handModels_[0] && handModels_[0]->IsLoaded()) || (handModels_[1] && handModels_[1]->IsLoaded());
		if (!showDebugUI && !showXR && !hasHandModel)
			return;
		BeginFrame();

		if (hasHandModel)
			DrawHandUI();
		if (showXR)
			DrawXRUI();
		if (showDebugUI)
			DrawDebugUI();

		fe::EditableGame::DrawDebugUI();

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
			grabbedHand_ < 0 ? "-" : (grabbedHand_ == 0 ? "left" : "right"));
		ImGui::End();
	}

	void DrawHandUI()
	{
		ImGui::Begin("Hand Grip");
		HandModel* debugHand = handModels_[1] ? handModels_[1].get() : handModels_[0].get();
		if (!debugHand || !debugHand->IsLoaded())
		{
			ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Hand.glb failed to load");
			ImGui::End();
			return;
		}

		if (ImGui::SliderFloat("Grip (0 open - 1 closed)", &handGrip_, 0.0f, 1.0f, "%.3f"))
		{
			for (auto& model : handModels_) if (model) model->SetGrip(handGrip_);
		}
		ImGui::Text("Animation: %s (%.4fs)", debugHand->GetAnimationName().c_str(), debugHand->GetDuration());
		ImGui::Text("Armature: %s - %zu bones / %zu joints",
			debugHand->GetArmatureName().c_str(), debugHand->GetBoneNames().size(),
			debugHand->GetBoneNames().size());

		if (ImGui::DragFloat("Scale", &handScale_, 0.1f, 0.1f, 50.0f))
		{
			if (handModels_[1])
				handModels_[1]->SetPlacement(handPosition_, handScale_);
		}

		else if (ImGui::DragFloat3("Position", glm::value_ptr(handPosition_), 0.05f))
		{
			if (handModels_[1]) handModels_[1]->SetPlacement(handPosition_, handScale_);
		}

		if (ImGui::CollapsingHeader("Bones"))
			for (const std::string& bone : debugHand->GetBoneNames())
				ImGui::BulletText("%s", bone.c_str());
		ImGui::End();
	}

	void DrawDebugUI()
	{
		ImGui::Begin("SuperFlight");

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
	fe::xr::OpenXR::InputState GetWorldInputState() const
	{
		const glm::vec3 origin = player ? player->state.position : glm::vec3(0.0f);
		const glm::quat rotation = glm::angleAxis(playerYaw, glm::vec3(0.0f, 1.0f, 0.0f));
		return GetOpenXR().GetWorldInputState(origin + positionOffset, rotation);
	}

	bool showDebugUI = false;
	// Desktop mouse look: while true the cursor is grabbed and mouse motion
	// rotates the camera. ESC releases it, clicking the scene/F2 grabs it again.
	bool desktopMouseLook_ = false;

	std::unique_ptr<HandModel> handModels_[2];
	float handGrip_ = 0.0f;
	float handScale_ = 0.1f;
	glm::vec3 handPosition_{0.0f, 32.0f, 8.4f};

	// Pointer/laser state (right controller aim pose)
	bool laserActive_ = false;
	bool laserHit_ = false;
	bool laserHitPrev_ = false;
	glm::vec3 laserOrigin_{0.0f};
	glm::vec3 laserDir_{0.0f, 0.0f, -1.0f};
	glm::vec3 laserEnd_{0.0f};
	float laserMaxDistance_ = 12.0f;
	std::shared_ptr<fe::Object> laserHitObject_;
	bool grabbedByLaser_ = false;
	float grabLaserDistance_ = 1.0f;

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
	std::shared_ptr<fe::Object> bowl_;
	glm::vec3 bowlCenter_{0.0f, 0.0f, 8.4f};
	size_t ballsSpawned_ = 0;
	bool ballKeyWasDown_ = false;

	const glm::vec3 playerSpawn{0.0f, 33.0f, 10.0f};

	float walkSpeed = 25.0f;
	float sprintSpeed = 40.0f;

	std::unique_ptr<ChunkManager> chunkManager = std::make_unique<ChunkManager>(4);
	std::unique_ptr<fe::TunnelGenerator> tunnel_;
	bool tunnelEnabled_ = true;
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
	std::shared_ptr<fe::Object> ball_;
	std::vector<std::shared_ptr<fe::Object>> grabbable_;
	float ballRadius_ = 0.25f;
	std::shared_ptr<fe::Object> grabbed_;
	int grabbedHand_ = -1;
	glm::vec3 grabOffset_{0.0f};
	glm::quat grabRotation_{1.0f, 0.0f, 0.0f, 0.0f};
	bool grabWasStatic_ = false;
};
