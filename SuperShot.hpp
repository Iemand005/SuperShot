#pragma once

#include <algorithm>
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
		// Grab the mouse for mouselook. Without this relative mouse mode never
		// engages on the web (pointer lock needs the grab), so mouselook dies.
		window->StartMouseCapture();
	}

	void Step() override
	{
		ProcessInput();
		const float dt = static_cast<float>(fpsCounter.deltaTime);
		auto *window = getWindow<fe::SDLWindow>();

		// Keyboard controls re-enabled: WASD moves the player (Space up,
		// LeftShift down, LeftCtrl sprint). Mouse look is unaffected.
		WalkingUpdate(window, dt);

		const bool spawnBallDown = window->IsKeyDown(SDL_SCANCODE_B);
		if (spawnBallDown && !ballKeyWasDown_)
			CreateBall();
		ballKeyWasDown_ = spawnBallDown;

		// Terrain is disabled: no chunks are streamed, so there is nothing
		// under the player and they float in the tunnel.
		Update();


		HandleXRInputs();
		UpdateControllerCubes(dt);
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
		HandleXRInputs();
		UpdateControllerCubes(dt);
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
		// Landing strip / throwing lane removed: the player floats in the
		// open tunnel instead of standing on a floor.
		if (tunnelEnabled_)
			CreateTunnel();
		CreateBow();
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
			hands_[i].cube->visible = active[i];
		}
	}

	void CreateBow()
	{
		// Simple bow body attached to the left hand (vertical rectangle).
		bowRod_ = AddCube("BowBody", {0.45f, 0.28f, 0.14f}, 1.0f, playerSpawn + glm::vec3(-0.25f, 1.2f, -0.3f));
		bowRod_->state.scale = glm::vec3(0.025f, 0.32f, 0.06f);
		bowRod_->visible = false;

		// A ready arrow that sits in the left hand and slides back when pulled.
		bowArrow_ = AddCube("BowArrow", {0.90f, 0.88f, 0.72f}, 1.0f, playerSpawn + glm::vec3(-0.25f, 1.2f, -0.3f));
		bowArrow_->state.scale = ArrowVisualScale();
		bowArrow_->visible = false;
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
		const glm::vec3 &bmin, const glm::vec3 &bmax, float &hitT)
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
		hitT = tmin;
		return true;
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
		if ((useAim || poseActive[1]) && !bowGrabbed_) {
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

		UpdateBow(dt, input, gripPos, gripRot, poseActive, gripDown, aimPos, aimRot, useAim || poseActive[1]);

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
				// Right grip is reserved for bow pulling while the bow is active.
				if (i == 1 && bowRod_ && bowRod_->visible)
					continue;
				std::shared_ptr<fe::Object> object = findTouched(gripPos[i], hands_[i].scale);
				bool byLaser = false;
				if (!object && i == 1 && laserHit_ && laserHitObject_ && !bowGrabbed_) {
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
			bowGrabbed_ = false;
			bowPull_ = 0.0f;
			bowGrabPullOffset_ = 0.0f;
			bowHapticTimer_ = 0.0f;
			bowRightGripWasDown_ = rightGripNow;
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
		const glm::vec3 tip = leftPos + upDir * (-0.02f);
		const glm::vec3 arrowRestPos = tip + forwardDir * (arrowLength_ * 0.5f);
		const glm::vec3 nockRest = arrowRestPos; // grab/pull reference (arrow rest)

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
			if (bowPull_ >= bowMinPullToFire_)
			{
				fe::Log("[SuperShot] Bow shoot release (pull=" + std::to_string(bowPull_) + ")");
				std::cout << "[SuperShot] Bow shoot release pull=" << bowPull_ << std::endl;
				FireArrow(arrowRestPos + backDir * bowPull_, forwardDir, bowPull_ / bowMaxPull_);
			}
			else
			{
				fe::Log("[SuperShot] Bow released without firing (pull too small)");
				std::cout << "[SuperShot] Bow released without firing pull=" << bowPull_ << std::endl;
			}
			bowGrabbed_ = false;
			bowPull_ = 0.0f;
			bowGrabPullOffset_ = 0.0f;
			bowHapticTimer_ = 0.0f;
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
					bowHapticTimer_ = 0.0f;
					fe::Log("[SuperShot] Bow GRABBED");
					std::cout << "[SuperShot] Bow GRABBED offset=" << bowGrabPullOffset_ << std::endl;
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.35f, 0.04f);
					xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.2f, 0.03f);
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
			bowHapticTimer_ -= dt;
			if (bowHapticTimer_ <= 0.0f)
			{
				const float pullRatio = bowMaxPull_ > 0.0f ? (bowPull_ / bowMaxPull_) : 0.0f;
				const float amp = 0.05f + 0.65f * pullRatio;
				xr.TriggerHaptic(fe::xr::OpenXR::Hand::Right, amp, 0.03f);
				xr.TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.03f + 0.20f * pullRatio, 0.03f);
				// Faster pulses as pull increases.
				bowHapticTimer_ = 0.09f - 0.05f * pullRatio;
			}
		}

		bowRightGripWasDown_ = rightGripNow;

		// Bow body: simple vertical rectangle attached to left hand, oriented in pointer/aim space.
		bowRod_->SetPosition(tip);
		bowRod_->SetOrientation(pointerOrient);
		bowRod_->SetScale(glm::vec3(0.025f, 0.32f, 0.06f)); // width (X), height (Y/up), thickness (Z/forward)
		bowRod_->visible = leftActive;

		// Always-ready arrow: sits in the hand and slides back with pull.
		const glm::vec3 arrowPos = arrowRestPos + backDir * bowPull_;
		if (bowArrow_)
		{
			bowArrow_->SetPosition(arrowPos);
			bowArrow_->SetOrientation(RotationFromTo(glm::vec3(0.0f, 0.0f, 1.0f), forwardDir));
			bowArrow_->SetScale(ArrowVisualScale());
			bowArrow_->visible = leftActive;
		}
	}

	glm::vec3 ArrowVisualScale() const
	{
		return glm::vec3(arrowRadius_, arrowRadius_, arrowLength_);
	}

	void FireDesktopArrow()
	{
		if (!camera)
			return;
		// Fire from just in front of the camera along the aim direction, full draw.
		FireArrow(camera->GetPos() + camera->front * 0.5f, camera->front, 1.0f);
	}

	void FireArrow(const glm::vec3 &spawnPos, const glm::vec3 &dir, float pullRatio)
	{
		pullRatio = std::clamp(pullRatio, 0.0f, 1.0f);
		if (pullRatio <= 0.01f)
			return;

		const glm::vec3 aimDir = glm::normalize(dir);
		auto arrow = std::make_shared<fe::Object>(fe::Primitives::GenerateCube(1.0f));
		arrow->name = "Arrow";
		arrow->color = glm::vec3(0.90f, 0.88f, 0.72f); // match ready-arrow color
		arrow->isStatic = false;
		arrow->SetScale(ArrowVisualScale());
		arrow->SetPosition(spawnPos);
		arrow->SetOrientation(RotationFromTo(glm::vec3(0.0f, 0.0f, 1.0f), aimDir));

		if (auto *physics = GetPhysicsFactory())
		{
			auto body = physics->CreateSphereObject(arrowRadius_, true);
			if (body)
			{
				body->SetPosition(spawnPos);
				body->SetRotation(arrow->state.orientation);
				// Shot strength
				const float speed = (10.0f + 55.0f * pullRatio * pullRatio);
				body->SetLinearVelocity(aimDir * speed);
				body->SetAngularVelocity(glm::vec3(0.0f));
				arrow->SetPhysicsObject(std::move(body));
			}
		}

		scene->AddObject(arrow);
		arrow->SetScale(ArrowVisualScale());
		arrows_.push_back({arrow, spawnPos, arrowLifeSeconds_});
		GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.15f + 0.75f * pullRatio, 0.06f);
		GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.10f + 0.35f * pullRatio, 0.05f);
	}

	void SpawnTarget()
	{
		static int targetId = 0;
		auto target = std::make_shared<fe::Object>(fe::Primitives::GenerateCube(0.35f));
		target->name = "Target" + std::to_string(++targetId);
		target->color = glm::vec3(0.95f, 0.25f, 0.2f);
		target->isStatic = true;

		const glm::vec3 center = player ? (player->state.position + glm::vec3(0.0f, 1.4f, -6.0f)) : glm::vec3(0.0f, 1.5f, -6.0f);
		const float lane = ((static_cast<int>(targetId) % 5) - 2) * 0.8f;
		const float y = ((static_cast<int>(targetId) % 3) - 1) * 0.5f;
		const bool fromLeft = (targetId % 2) == 0;
		const glm::vec3 pos = center + glm::vec3(fromLeft ? -6.0f : 6.0f, y, lane * 0.2f);
		const glm::vec3 vel = glm::vec3(fromLeft ? 1.8f : -1.8f, 0.0f, 0.0f);
		target->SetPosition(pos);
		scene->AddObject(target);
		targets_.push_back({target, vel, 12.0f});
	}

	void UpdateProjectilesAndTargets(float dt)
	{
		targetSpawnTimer_ -= dt;
		if (targetSpawnTimer_ <= 0.0f)
		{
			SpawnTarget();
			targetSpawnTimer_ = 1.2f;
		}

		for (auto &t : targets_)
		{
			if (!t.object) continue;
			if (!t.hit)
			{
				t.object->SetPosition(t.object->state.position + t.velocity * dt);
				t.life -= dt;
			}
			else if (!t.object->physicsObject)
			{
				// No physics engine: fall back to simple gravity.
				t.velocity.y -= 20.0f * dt;
				t.object->SetPosition(t.object->state.position + t.velocity * dt);
			}
		}

		// Arrow-vs-target collision: sweep the arrow center segment against the
		// expanded target box. This prevents fast arrows tunneling through cubes.
		for (auto &a : arrows_)
		{
			if (!a.object) continue;
			a.life -= dt;
			const glm::vec3 curr = a.object->physicsObject ? a.object->physicsObject->GetPosition() : a.object->state.position;
			const glm::vec3 prev = a.prevPos;
			a.object->SetPosition(curr);

			if (a.life <= 0.0f) {
				a.prevPos = curr;
				continue;
			}

			const glm::quat arrowOrientation = a.object->state.orientation;
			const glm::vec3 aimDir = glm::normalize(arrowOrientation * glm::vec3(0.0f, 0.0f, 1.0f));
			const glm::vec3 arrowVel = a.object->physicsObject ? a.object->physicsObject->GetLinearVelocity() : glm::vec3(0.0f);

			for (auto &t : targets_)
			{
				if (!t.object || t.life <= 0.0f) continue;
				const glm::vec3 center = t.object->state.position;
				// Target cube is 0.35 units wide; expand by arrow radius + small slop.
				const float half = 0.175f * std::max(0.1f, t.object->state.scale.x) + arrowRadius_ + 0.02f;
				const glm::vec3 bmin = center - glm::vec3(half);
				const glm::vec3 bmax = center + glm::vec3(half);
				const glm::vec3 clamped = glm::clamp(curr, bmin, bmax);
				const bool inside = (glm::length(curr - clamped) <= 0.0001f);
				float hitT = 0.0f;
				const bool sweptHit = SegmentIntersectsAABB(prev, curr, bmin, bmax, hitT);
				if (inside || sweptHit)
				{
					if (inside) hitT = 1.0f;
					const glm::vec3 hitPoint = prev + (curr - prev) * hitT;
					// Embed the arrow tip a little into the target surface.
					const glm::vec3 stuckWorldPos = hitPoint - aimDir * (arrowLength_ * 0.5f - 0.12f);

					// Attach the stuck arrow as a child of the target so it falls with it.
					auto stuck = std::make_unique<fe::Object>(fe::Primitives::GenerateCube(1.0f));
					stuck->name = "StuckArrow";
					stuck->color = a.object->color;
					stuck->isStatic = true;
					stuck->SetScale(ArrowVisualScale());
					const glm::quat targetRot = t.object->state.orientation;
					const glm::quat localRot = glm::inverse(targetRot) * arrowOrientation;
					const float targetScale = std::max(0.1f, t.object->state.scale.x);
					const glm::vec3 localPos = (glm::inverse(targetRot) * (stuckWorldPos - center)) / targetScale;
					stuck->SetPosition(localPos);
					stuck->SetOrientation(localRot);
					t.object->AddChild(std::move(stuck));

					// Remove the flying arrow. Its physics body is destroyed with it.
					scene->RemoveObject(a.object);
					a.object.reset();
					a.life = 0.0f;

					if (!t.hit)
					{
						t.hit = true;
						if (auto *physics = GetPhysicsFactory())
						{
							auto body = physics->CreateObject(glm::vec3(0.35f) * targetScale, true, true);
							if (body)
							{
								body->SetPosition(center);
								body->SetRotation(t.object->state.orientation);
								const float arrowSpeed = glm::length(arrowVel);
								body->SetLinearVelocity(t.velocity + aimDir * (arrowSpeed * 0.12f));
								const glm::vec3 offset = hitPoint - center;
								body->SetAngularVelocity(glm::cross(offset, aimDir) * (2.0f + arrowSpeed * 0.05f));
								t.object->SetPhysicsObject(std::move(body));
							}
						}
						else
						{
							t.velocity += aimDir * (glm::length(arrowVel) * 0.12f);
						}
						// Physics engine present: gravity makes the hit target fall.
						t.object->isStatic = false;
					}
					GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Right, 0.4f, 0.04f);
					GetOpenXR().TriggerHaptic(fe::xr::OpenXR::Hand::Left, 0.2f, 0.03f);
					break;
				}
			}
			a.prevPos = curr;
		}

		auto cleanArrows = [&](auto &arr) {
			for (size_t i = 0; i < arr.size(); )
			{
				bool dead = !arr[i].object || arr[i].life <= 0.0f;
				if (!dead)
				{
					const glm::vec3 p = arr[i].object->state.position;
					const glm::vec3 c = player ? player->state.position : glm::vec3(0.0f);
					if (glm::length(p - c) > 60.0f) dead = true;
				}
				if (dead)
				{
					if (arr[i].object) scene->RemoveObject(arr[i].object);
					arr.erase(arr.begin() + static_cast<long long>(i));
				}
				else ++i;
			}
		};
		cleanArrows(arrows_);

		for (size_t i = 0; i < targets_.size(); )
		{
			bool dead = !targets_[i].object;
			if (!dead)
			{
				const glm::vec3 p = targets_[i].object->state.position;
				const glm::vec3 c = player ? player->state.position : glm::vec3(0.0f);
				if (targets_[i].hit)
					dead = p.y < -8.0f || glm::length(p - c) > 40.0f;
				else
					dead = targets_[i].life <= 0.0f || std::abs(p.x - c.x) > 10.0f || p.y < -5.0f;
			}
			if (dead)
			{
				if (targets_[i].object) scene->RemoveObject(targets_[i].object);
				targets_.erase(targets_.begin() + static_cast<long long>(i));
			}
			else ++i;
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
		// Floating: no terrain and no physics character, so gravity never
		// pulls the player down and the camera stays put inside the tunnel.
		player->gravityEnabled = false;
		player->jumpSpeed = 7.07f;
		player->moveSpeed = walkSpeed;
		// The table that used to define the bowl position is gone with the
		// terrain, so spawn balls just in front of the player instead.
		bowlCenter_ = playerSpawn + glm::vec3(0.0f, 1.2f, -2.0f);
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

		// The debug UI visibility is now managed by the engine (XRGame::showDebugUI).
		// No per-game copy is maintained; ToggleDebugUI/IsDebugUIVisible delegate
	std::unique_ptr<HandModel> handModels_[2];
		// to the engine, and drawUI checks the engine's state.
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
	std::shared_ptr<fe::Object> ball_;
	std::vector<std::shared_ptr<fe::Object>> grabbable_;
	float ballRadius_ = 0.25f;
	std::shared_ptr<fe::Object> grabbed_;
	int grabbedHand_ = -1;
	glm::vec3 grabOffset_{0.0f};
	glm::quat grabRotation_{1.0f, 0.0f, 0.0f, 0.0f};
	bool grabWasStatic_ = false;

	// Simple bow/arrow prototype
	std::shared_ptr<fe::Object> bowRod_;
	std::shared_ptr<fe::Object> bowArrow_;
	bool bowGrabbed_ = false;
	bool bowRightGripWasDown_ = false;
	float bowPull_ = 0.0f;
	float bowGrabPullOffset_ = 0.0f;
	float bowMaxPull_ = 0.35f;
	float bowMinPullToFire_ = 0.06f;
	float bowGrabRadius_ = 0.30f;
	float bowRodLength_ = 0.55f;
	float bowHapticTimer_ = 0.0f;
	float arrowRadius_ = 0.025f;
	float arrowLength_ = 0.35f;
	float arrowMaxSpeed_ = 40.0f;
	float arrowLifeSeconds_ = 8.0f;

	struct ArrowShot {
		std::shared_ptr<fe::Object> object;
		glm::vec3 prevPos{0.0f};
		float life = 0.0f;
	};
	struct TargetCube {
		std::shared_ptr<fe::Object> object;
		glm::vec3 velocity{0.0f};
		float life = 0.0f;
		bool hit = false;
	};
	std::vector<ArrowShot> arrows_;
	std::vector<TargetCube> targets_;
	float targetSpawnTimer_ = 0.5f;
};
