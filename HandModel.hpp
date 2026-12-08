#pragma once

#include <memory>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <Object.hpp>
#include <Mesh.hpp>
#include "ModelLoader.hpp"

// Hand model loaded from a glTF/GLB file.
// The GLB-parsing and skinning logic is shared with ModelLoader,
// but HandModel keeps its own skinning state to avoid include dependency issues.
// fe::Object and fe::Mesh types are forward-declared/defined through the engine includes.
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
	void SetPlacement(const glm::vec3& position, const glm::vec3& scale);

private:
	bool loaded_ = false;
	std::shared_ptr<fe::Object> root_;
	std::string armatureName_;
	std::string animationName_;
	std::vector<std::string> boneNames_;

	std::vector<fe::Object*> bones_;
	std::vector<glm::mat4> inverseBindMatrices_;
	std::vector<glm::mat4> skinMatrices_;
	std::vector<fe::SkinData::AnimationChannel> channels_;
	std::vector<fe::SkinData::SkinnedMesh> skinnedMeshes_;

	float duration_ = 0.0f;
	float grip_ = 0.0f;

	void ApplySkin();
};
