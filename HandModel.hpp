#pragma once

#include <memory>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <Object.hpp>
#include <Mesh.hpp>

// Hand model loaded from a glTF/GLB file.
// The GLB-parsing and skinning logic is shared with ModelLoader,
// but HandModel keeps its own skinning state to avoid include dependency issues.
// fe::Object and fe::Mesh types are forward-declared/defined through the engine includes.
class fe::Object;

class HandModel
{
public:
	// Loads the hand model from *path*.
	explicit HandModel(const std::string& path);

	bool IsLoaded() const { return loaded_; }
	std::shared_ptr<fe::Object> GetRoot() const { return root_; }

	const std::string& GetArmatureName() const { return armatureName_; }
	const std::vector<std::string>& GetBoneNames() const { return boneNames_; }
	const std::string& GetAnimationName() const { return animationName_; }
	float GetDuration() const { return duration_; }

	float GetGrip() const { return grip_; }
	void SetGrip(float value);

	void SetPlacement(const glm::vec3& position, float scale);

private:

	struct SkinnedMesh
	{
		fe::Mesh<fe::Vertex>* mesh = nullptr;
		std::vector<glm::vec3> restPositions;
		std::vector<glm::vec3> restNormals;
		std::vector<glm::uvec4> jointIndices;
		std::vector<glm::vec4> weights;
	};

	bool loaded_ = false;
	std::shared_ptr<fe::Object> root_;
	std::string armatureName_;
	std::string animationName_;
	std::vector<std::string> boneNames_;

	std::vector<fe::Object*> nodes_;
	std::vector<fe::Object*> bones_;
	std::vector<glm::mat4> inverseBindMatrices_;
	std::vector<glm::mat4> skinMatrices_;

	struct AnimationChannel
	{
		fe::Object* target = nullptr;
		int path = 0; // 0=translation, 1=rotation, 2=scale
		std::vector<float> times;
		std::vector<glm::vec3> translations;
		std::vector<glm::quat> rotations;
		std::vector<glm::vec3> scales;
		float duration = 0.0f;
	};
	std::vector<AnimationChannel> channels_;

	std::vector<SkinnedMesh> skinnedMeshes_;

	float duration_ = 0.0f;
	float grip_ = 0.0f;

	void ApplySkin();
};
