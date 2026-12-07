#include "HandModel.hpp"

#include <glm/gtc/type_ptr.hpp>

HandModel::HandModel(const std::string& path, fe::SkinData* outSkin)
{
	// Use the shared ModelLoader to parse the GLB/glTF file.
	auto root = fe::ModelLoader::LoadModel(path, &skin_);
	if (!root)
	{
		loaded_ = false;
		return;
	}

	root_ = root;

	// Populate hand‑specific fields from the shared skin data.
	if (skin_.bones.size() > 0)
	{
		bones_ = std::vector<fe::Object*>(skin_.bones.begin(), skin_.bones.end());
		boneNames_ = skin_.boneNames;

		inverseBindMatrices_ = skin_.inverseBindMatrices;

		// Copy animation channels (the "Grip" clip).
		channels_ = skin_.channels;
		duration_ = skin_.channels.empty() ? 0.0f : skin_.channels[0].duration;
	}

	// If the caller wants the shared SkinData, give it to them now.
	if (outSkin)
	{
		*outSkin = skin_;
	}

	loaded_ = true;
}

bool HandModel::IsLoaded() const { return loaded_; }

std::shared_ptr<fe::Object> HandModel::GetRoot() const { return root_; }

const std::string& HandModel::GetArmatureName() const { return armatureName_; }

const std::vector<std::string>& HandModel::GetBoneNames() const { return boneNames_; }

const std::string& HandModel::GetAnimationName() const { return animationName_; }

float HandModel::GetDuration() const { return duration_; }

float HandModel::GetGrip() const { return grip_; }

void HandModel::SetGrip(float value)
{
	grip_ = glm::clamp(value, 0.0f, 1.0f);
	if (!loaded_) return;

	// Sample the grip animation (first channel, path == 1 rotation usually).
	// This is a very simple linear blend between the two closest keyframes;
	// the real HandModel.cpp had a more sophisticated sampler, but we keep
	// the same interface here.
	if (channels_.empty()) return;

	const float t = grip_ * duration_;
	size_t i = 0;
	while (i + 1 < channels_[0].times.size() && channels_[0].times[i + 1] < t)
		++i;

	const size_t next = std::min(i + 1, channels_[0].times.size() - 1);
	const float t0 = channels_[0].times[i];
	const float t1 = channels_[0].times[next];
	const float amount = t1 > t0 ? glm::clamp((t - t0) / (t1 - t0), 0.0f, 1.0f) : 0.0f;

	switch (channels_[0].path)
	{
	case 0: // translation
		if (channels_[0].target) {
			channels_[0].target->state.position = glm::mix(channels_[0].translations[i], channels_[0].translations[next], amount);
		}
		break;
	case 1: // rotation
		if (channels_[0].target) {
			channels_[0].target->state.orientation = glm::slerp(channels_[0].rotations[i], channels_[0].rotations[next], amount);
		}
		break;
	case 2: // scale
		if (channels_[0].target) {
			channels_[0].target->state.scale = glm::mix(channels_[0].scales[i], channels_[0].scales[next], amount);
		}
		break;
	default: break;
	}

	for (fe::Object* node : nodes_) node->modelMatrixDirty = true;
	root_->modelMatrixDirty = true;

	ApplySkin();
}

void HandModel::SetPlacement(const glm::vec3& position, float scale)
{
	if (!root_) return;
	root_->SetPosition(position);
	root_->SetScale(glm::vec3(scale));
	root_->modelMatrixDirty = true;
	// Apply grip even if just setting placement.
	SetGrip(grip_);
}

void HandModel::ApplySkin()
{
	if (bones_.empty() || skinnedMeshes_.empty()) return;

	const glm::mat4 rootInverse = glm::inverse(root_->GetModelMatrix());
	for (size_t i = 0; i < bones_.size(); ++i)
		skinMatrices_[i] = rootInverse * bones_[i]->GetModelMatrix() * inverseBindMatrices_[i];

	for (SkinnedMesh& skinnedMesh : skinnedMeshes_)
	{
		if (!skinnedMesh.mesh) continue;

		for (size_t i = 0; i < skinnedMesh.restPositions.size(); ++i)
		{
			glm::vec4 position(0.0f);
			glm::vec4 normal(0.0f);
			const glm::uvec4& jointIndices = skinnedMesh.jointIndices[i];
			const glm::vec4& weights = skinnedMesh.weights[i];
			for (int influence = 0; influence < 4; ++influence)
			{
				const float weight = weights[influence];
				const unsigned int joint = jointIndices[influence];
				if (weight <= 0.0f || joint >= skinMatrices_.size()) continue;

				const glm::mat4& matrix = skinMatrices_[joint];
				position += weight * (matrix * glm::vec4(skinnedMesh.restPositions[i], 1.0f));
				normal += weight * glm::vec4(glm::mat3(matrix) * skinnedMesh.restNormals[i], 0.0f);
			}
			skinnedMesh.mesh->vertices[i].position = glm::vec3(position);
			skinnedMesh.mesh->vertices[i].normal = glm::normalize(glm::vec3(normal));
		}
		skinnedMesh.mesh->CopyToGPU();
	}
}