#pragma once

#include <memory>
#include <string>
#include <vector>

#include <fe/Mesh.hpp>
#include <fe/ModelLoader.hpp>
#include <fe/Object.hpp>
#include <glm/glm.hpp>

// Hand model loaded from a glTF/GLB file.  Shares the GLB‑parsing code
// with ModelLoader::LoadModel (the heavy lifting is shared; HandModel keeps
// the per‑mesh skinning state and the grip‑animation blending).
class HandModel
{
public:
	// Loads the hand model from *path*.  If *outSkin* is non‑null the
	// returned object’s skeleton / inverse‑bind matrices / animation channels
	// will also be populated (shared with ModelLoader).
	explicit HandModel(const std::string& path, fe::SkinData* outSkin = nullptr);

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
	// Shared skin data filled in by ModelLoader.
	fe::SkinData skin_;

	// Hand‑specific per‑mesh skinning data (kept separate so the engine’s
	// mesh format doesn’t leak into the loader).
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

	float duration_ = 0.0f;
	float grip_ = 0.0f;
};