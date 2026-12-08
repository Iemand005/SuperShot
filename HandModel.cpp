#include "HandModel.hpp"

#include <algorithm>
#include <iostream>

namespace {

bool HasRenderableMesh(const fe::Object& object)
{
	if (!object.meshes.empty())
		return true;
	for (const auto& child : object.children)
		if (HasRenderableMesh(*child))
			return true;
	return false;
}

}

HandModel::HandModel(const std::string& path)
{
	fe::SkinData skin;
	root_ = fe::ModelLoader::LoadModel(path, &skin);
	if (!root_ || !HasRenderableMesh(*root_))
	{
		std::cerr << "[HandModel] No renderable geometry in " << path << std::endl;
		root_.reset();
		return;
	}

	armatureName_ = std::move(skin.armatureName);
	animationName_ = std::move(skin.animationName);
	boneNames_ = std::move(skin.boneNames);
	bones_ = std::move(skin.boneNodes);
	inverseBindMatrices_ = std::move(skin.inverseBindMatrices);
	channels_ = std::move(skin.channels);
	skinnedMeshes_ = std::move(skin.skinnedMeshes);
	skinMatrices_.resize(bones_.size(), glm::mat4(1.0f));
	for (const auto& channel : channels_)
		duration_ = std::max(duration_, channel.duration);

	loaded_ = true;
	ApplySkin();
}

void HandModel::SetGrip(float value)
{
	grip_ = glm::clamp(value, 0.0f, 1.0f);
	if (!loaded_)
		return;

	const float t = grip_ * duration_;
	for (auto& channel : channels_)
	{
		if (!channel.target || channel.times.empty())
			continue;
		const size_t last = channel.times.size() - 1;
		size_t i = 0;
		while (i < last && channel.times[i + 1] < t)
			++i;
		const size_t next = std::min(i + 1, last);
		const float t0 = channel.times[i];
		const float t1 = channel.times[next];
		const float amount = t1 > t0
			? glm::clamp((t - t0) / (t1 - t0), 0.0f, 1.0f)
			: 0.0f;

		if (channel.path == 0 && channel.translations.size() > next)
			channel.target->state.position = glm::mix(channel.translations[i], channel.translations[next], amount);
		else if (channel.path == 1 && channel.rotations.size() > next)
			channel.target->state.orientation = glm::slerp(channel.rotations[i], channel.rotations[next], amount);
		else if (channel.path == 2 && channel.scales.size() > next)
			channel.target->state.scale = glm::mix(channel.scales[i], channel.scales[next], amount);
		channel.target->modelMatrixDirty = true;
	}

	root_->modelMatrixDirty = true;
	ApplySkin();
}

void HandModel::SetPlacement(const glm::vec3& position, float scale)
{
	SetPlacement(position, glm::vec3(scale));
}

void HandModel::SetPlacement(const glm::vec3& position, const glm::vec3& scale)
{
	if (!root_)
		return;
	root_->SetPosition(position);
	root_->SetScale(scale);
	root_->modelMatrixDirty = true;
	SetGrip(grip_);
}

void HandModel::ApplySkin()
{
	if (bones_.empty() || skinnedMeshes_.empty())
		return;

	const glm::mat4 rootInverse = glm::inverse(root_->GetModelMatrix());
	for (size_t i = 0; i < bones_.size(); ++i)
	{
		if (!bones_[i] || i >= inverseBindMatrices_.size())
			continue;
		skinMatrices_[i] = rootInverse * bones_[i]->GetModelMatrix() * inverseBindMatrices_[i];
	}

	for (fe::SkinData::SkinnedMesh& skinnedMesh : skinnedMeshes_)
	{
		if (!skinnedMesh.mesh)
			continue;

		for (size_t i = 0; i < skinnedMesh.restPositions.size(); ++i)
		{
			glm::vec4 position(0.0f);
			glm::vec4 normal(0.0f);
			float totalWeight = 0.0f;
			const glm::uvec4& jointIndices = skinnedMesh.jointIndices[i];
			const glm::vec4& weights = skinnedMesh.weights[i];
			for (int influence = 0; influence < 4; ++influence)
			{
				const float weight = weights[influence];
				const unsigned int joint = jointIndices[influence];
				if (weight <= 0.0f || joint >= skinMatrices_.size())
					continue;

				const glm::mat4& matrix = skinMatrices_[joint];
				position += weight * (matrix * glm::vec4(skinnedMesh.restPositions[i], 1.0f));
				normal += weight * glm::vec4(glm::mat3(matrix) * skinnedMesh.restNormals[i], 0.0f);
				totalWeight += weight;
			}
			if (totalWeight > 0.0f)
			{
				skinnedMesh.mesh->vertices[i].position = glm::vec3(position) / totalWeight;
				const glm::vec3 skinnedNormal = glm::vec3(normal);
				skinnedMesh.mesh->vertices[i].normal = glm::dot(skinnedNormal, skinnedNormal) > 1e-8f
					? glm::normalize(skinnedNormal)
					: skinnedMesh.restNormals[i];
			}
			else
			{
				skinnedMesh.mesh->vertices[i].position = skinnedMesh.restPositions[i];
				skinnedMesh.mesh->vertices[i].normal = skinnedMesh.restNormals[i];
			}
		}
		// Avoid creating fallback OpenGL buffers before the renderer selects its backend.
		if (skinnedMesh.mesh->GetDevice())
			skinnedMesh.mesh->CopyToGPU();
	}
}
