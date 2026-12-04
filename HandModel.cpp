#define GLM_ENABLE_EXPERIMENTAL
#include "HandModel.hpp"

#include <cctype>
#include <functional>
#include <iostream>
#include <string>
#include <unordered_map>

#include <glm/ext/quaternion_common.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/matrix_decompose.hpp>

#include <stb_image.h>

// cgltf's implementation lives in FenixEngine's ModelLoader.cpp (Renderer lib).
#include "../FenixEngine/external/cgltf/cgltf.h"

namespace {

glm::vec3 ReadVec3(const cgltf_accessor* accessor, cgltf_size index, const glm::vec3& fallback = glm::vec3(0.0f))
{
	if (!accessor)
		return fallback;
	cgltf_float values[3] = {0.0f, 0.0f, 0.0f};
	if (!cgltf_accessor_read_float(accessor, index, values, 3))
		return fallback;
	return glm::make_vec3(values);
}

glm::vec4 ReadVec4(const cgltf_accessor* accessor, cgltf_size index, const glm::vec4& fallback = glm::vec4(0.0f))
{
	if (!accessor)
		return fallback;
	cgltf_float values[4] = {0.0f, 0.0f, 0.0f, 0.0f};
	if (!cgltf_accessor_read_float(accessor, index, values, 4))
		return fallback;
	return glm::make_vec4(values);
}

void ApplyNodeTransform(fe::Object& object, const cgltf_node& node)
{
	if (node.has_matrix)
	{
		glm::mat4 matrix = glm::make_mat4(node.matrix);
		glm::vec3 skew;
		glm::vec4 perspective;
		glm::decompose(matrix, object.state.scale, object.state.orientation, object.state.position, skew, perspective);
	}
	else
	{
		object.state.position = glm::make_vec3(node.translation);
		object.state.orientation = glm::quat(
			node.rotation[3], node.rotation[0], node.rotation[1], node.rotation[2]);
		object.state.scale = node.has_scale ? glm::make_vec3(node.scale) : glm::vec3(1.0f);
	}
	object.modelMatrixDirty = true;
}

void ApplyBaseColorTexture(const cgltf_primitive* primitive, fe::Mesh<fe::Vertex>& mesh)
{
	if (!primitive->material)
		return;

	const cgltf_pbr_metallic_roughness& pbr = primitive->material->pbr_metallic_roughness;
	const cgltf_float* baseColor = pbr.base_color_factor;
	mesh.SetColor(glm::vec4(baseColor[0], baseColor[1], baseColor[2], baseColor[3]));
	mesh.hasTransparency = primitive->material->alpha_mode == cgltf_alpha_mode_blend || baseColor[3] < 0.99f;

	const cgltf_texture* texture = pbr.base_color_texture.texture;
	if (!texture || !texture->image)
		return;

	const cgltf_image* image = texture->image;
	if (image->buffer_view)
	{
		const auto* raw = static_cast<const uint8_t*>(image->buffer_view->buffer->data)
			+ image->buffer_view->offset;
		int width = 0, height = 0, channels = 0;
		uint8_t* pixels = stbi_load_from_memory(
			raw, static_cast<int>(image->buffer_view->size), &width, &height, &channels, 4);
		if (!pixels)
			return;

		fe::ImageData imageData;
		imageData.width = width;
		imageData.height = height;
		imageData.channels = 4;
		imageData.pixels.assign(pixels, pixels + width * height * 4);
		stbi_image_free(pixels);
		mesh.loadTexture(imageData);
	}
}

} // namespace

HandModel::HandModel(const std::string& path)
{
	root_ = std::make_shared<fe::Object>();
	root_->name = "Hand Model";

	cgltf_options options = {};
	cgltf_data* data = nullptr;
	if (cgltf_parse_file(&options, path.c_str(), &data) != cgltf_result_success)
	{
		std::cerr << "[HandModel] Failed to parse " << path << std::endl;
		return;
	}
	if (cgltf_load_buffers(&options, data, path.c_str()) != cgltf_result_success)
	{
		std::cerr << "[HandModel] Failed to load buffers for " << path << std::endl;
		cgltf_free(data);
		return;
	}

	std::unordered_map<const cgltf_node*, fe::Object*> nodeObjects;

	auto buildMesh = [&](fe::Object& object, const cgltf_mesh* mesh, bool skinned) {
		for (cgltf_size p = 0; p < mesh->primitives_count; ++p)
		{
			const cgltf_primitive* primitive = &mesh->primitives[p];
			const cgltf_accessor* positions = cgltf_find_accessor(primitive, cgltf_attribute_type_position, 0);
			if (!positions)
				continue;

			const cgltf_accessor* normals = cgltf_find_accessor(primitive, cgltf_attribute_type_normal, 0);
			const cgltf_accessor* uvs = cgltf_find_accessor(primitive, cgltf_attribute_type_texcoord, 0);
			const cgltf_size vertexCount = positions->count;

			std::vector<fe::Vertex> vertices(vertexCount);
			for (cgltf_size i = 0; i < vertexCount; ++i)
			{
				const glm::vec3 position = ReadVec3(positions, i);
				const glm::vec3 normal = ReadVec3(normals, i, glm::vec3(0.0f, 1.0f, 0.0f));
				const glm::vec2 uv = glm::vec2(ReadVec4(uvs, i, glm::vec4(0.0f)));
				vertices[i] = fe::Vertex(position.x, position.y, position.z,
					normal.x, normal.y, normal.z, uv.x, uv.y);
			}

			std::vector<unsigned int> indices;
			if (primitive->indices)
			{
				indices.resize(primitive->indices->count);
				for (cgltf_size i = 0; i < primitive->indices->count; ++i)
					indices[i] = static_cast<unsigned int>(cgltf_accessor_read_index(primitive->indices, i));
			}
			else
			{
				indices.resize(vertexCount);
				for (cgltf_size i = 0; i < vertexCount; ++i)
					indices[i] = static_cast<unsigned int>(i);
			}

			auto& meshRef = object.EmplaceMesh<fe::Vertex>(std::move(vertices), std::move(indices));
			ApplyBaseColorTexture(primitive, meshRef);
			object.color = glm::vec3(meshRef.GetColor());

			if (!skinned)
				continue;

			const cgltf_accessor* jointAccessor = cgltf_find_accessor(primitive, cgltf_attribute_type_joints, 0);
			const cgltf_accessor* weightAccessor = cgltf_find_accessor(primitive, cgltf_attribute_type_weights, 0);
			if (!jointAccessor || !weightAccessor)
				continue;

			SkinnedMesh skinnedMesh;
			skinnedMesh.mesh = &meshRef;
			skinnedMesh.restPositions.resize(vertexCount);
			skinnedMesh.restNormals.resize(vertexCount);
			skinnedMesh.jointIndices.resize(vertexCount);
			skinnedMesh.weights.resize(vertexCount);
			for (cgltf_size i = 0; i < vertexCount; ++i)
			{
				skinnedMesh.restPositions[i] = meshRef.vertices[i].position;
				skinnedMesh.restNormals[i] = meshRef.vertices[i].normal;
				const glm::uvec4 joints = glm::uvec4(ReadVec4(jointAccessor, i));
				const glm::vec4 weights = ReadVec4(weightAccessor, i);
				skinnedMesh.jointIndices[i] = joints;
				skinnedMesh.weights[i] = weights;
			}
			skinnedMeshes_.push_back(std::move(skinnedMesh));
		}
	};

	std::function<void(cgltf_node*, fe::Object*)> createNode =
		[&](cgltf_node* node, fe::Object* parent) {
			auto object = std::make_unique<fe::Object>();
			object->name = node->name ? node->name : "GLBNode";

			// glTF ignores the transform of a node carrying a skinned mesh.
			const bool skinned = node->skin != nullptr;
			if (skinned)
			{
				object->state.position = glm::vec3(0.0f);
				object->state.orientation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
				object->state.scale = glm::vec3(1.0f);
			}
			else
			{
				ApplyNodeTransform(*object, *node);
			}

			fe::Object* raw = object.get();
			nodeObjects[node] = raw;
			nodes_.push_back(raw);

			if (node->mesh)
				buildMesh(*raw, node->mesh, skinned);

			fe::Object* objectParent = skinned ? root_.get() : parent;
			if (objectParent)
				objectParent->AddChild(std::move(object));
			else
				root_->AddChild(std::move(object));

			for (cgltf_size i = 0; i < node->children_count; ++i)
				createNode(node->children[i], raw);
		};

	if (data->scene)
	{
		for (cgltf_size i = 0; i < data->scene->nodes_count; ++i)
			createNode(data->scene->nodes[i], nullptr);
	}

	for (cgltf_size s = 0; s < data->skins_count; ++s)
	{
		const cgltf_skin* skin = &data->skins[s];
		if (skin->name)
			armatureName_ = skin->name;
		for (cgltf_size j = 0; j < skin->joints_count; ++j)
		{
			auto it = nodeObjects.find(skin->joints[j]);
			if (it == nodeObjects.end())
				continue;

			bones_.push_back(it->second);
			const cgltf_node* joint = skin->joints[j];
			boneNames_.push_back(joint->name ? joint->name : ("Bone" + std::to_string(j)));
			glm::mat4 inverseBind = glm::mat4(1.0f);
			if (skin->inverse_bind_matrices)
			{
				cgltf_float matrix[16] = {};
				if (cgltf_accessor_read_float(skin->inverse_bind_matrices, j, matrix, 16))
					inverseBind = glm::make_mat4(matrix);
			}
			inverseBindMatrices_.push_back(inverseBind);
		}
	}
	skinMatrices_.resize(bones_.size(), glm::mat4(1.0f));

	if (data->animations_count > 0)
	{
		// Prefer the animation named "Grip" so the 0..1 slider drives it directly;
		// fall back to the first animation when no such clip exists.
		const cgltf_animation* animation = &data->animations[0];
		for (cgltf_size a = 0; a < data->animations_count; ++a)
		{
			const char* name = data->animations[a].name;
			if (!name)
				continue;
			const std::string clipName(name);
			if (clipName.size() == 4 &&
				std::tolower(static_cast<unsigned char>(clipName[0])) == 'g' &&
				std::tolower(static_cast<unsigned char>(clipName[1])) == 'r' &&
				std::tolower(static_cast<unsigned char>(clipName[2])) == 'i' &&
				std::tolower(static_cast<unsigned char>(clipName[3])) == 'p')
			{
				animation = &data->animations[a];
				break;
			}
		}
		animationName_ = animation->name ? animation->name : "Animation";

		for (cgltf_size a = 0; a < animation->channels_count; ++a)
		{
			const cgltf_animation_channel& source = animation->channels[a];
			if (!source.sampler || !source.target_node || !source.sampler->input || !source.sampler->output)
				continue;
			if (source.target_path == cgltf_animation_path_type_weights)
				continue;

			auto nodeIt = nodeObjects.find(source.target_node);
			if (nodeIt == nodeObjects.end())
				continue;

			AnimationChannel channel;
			channel.target = nodeIt->second;
			switch (source.target_path)
			{
			case cgltf_animation_path_type_translation: channel.path = 0; break;
			case cgltf_animation_path_type_rotation: channel.path = 1; break;
			case cgltf_animation_path_type_scale: channel.path = 2; break;
			default: continue;
			}

			const cgltf_accessor* times = source.sampler->input;
			const cgltf_accessor* values = source.sampler->output;
			const cgltf_size frames = std::min(times->count, values->count);
			channel.times.resize(frames);
			for (cgltf_size i = 0; i < frames; ++i)
			{
				cgltf_float time = 0.0f;
				cgltf_accessor_read_float(times, i, &time, 1);
				channel.times[i] = time;
			}

			if (times->has_max)
				duration_ = std::max(duration_, times->max[0]);
			else if (!channel.times.empty())
				duration_ = std::max(duration_, channel.times.back());

			if (channel.path == 0)
			{
				channel.translations.resize(frames);
				for (cgltf_size i = 0; i < frames; ++i)
					channel.translations[i] = ReadVec3(values, i);
			}
			else if (channel.path == 1)
			{
				channel.rotations.resize(frames);
				for (cgltf_size i = 0; i < frames; ++i)
				{
					const glm::vec4 q = ReadVec4(values, i, glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
					channel.rotations[i] = glm::quat(q.w, q.x, q.y, q.z);
				}
			}
			else
			{
				channel.scales.resize(frames);
				for (cgltf_size i = 0; i < frames; ++i)
					channel.scales[i] = ReadVec3(values, i, glm::vec3(1.0f));
			}
			channels_.push_back(std::move(channel));
		}
	}

	cgltf_free(data);
	loaded_ = true;
	SetGrip(0.0f);
}

void HandModel::SetPlacement(const glm::vec3& position, float scale)
{
	root_->SetPosition(position);
	root_->SetScale(glm::vec3(scale));
	root_->modelMatrixDirty = true;
	SetGrip(grip_);
}

void HandModel::SetGrip(float value)
{
	grip_ = glm::clamp(value, 0.0f, 1.0f);
	if (!loaded_)
		return;

	const float time = grip_ * duration_;
	for (const AnimationChannel& channel : channels_)
	{
		if (channel.times.empty() || !channel.target)
			continue;

		cgltf_size i = 0;
		while (i + 1 < channel.times.size() && channel.times[i + 1] < time)
			++i;

		const cgltf_size next = std::min(i + 1, channel.times.size() - 1);
		const float t0 = channel.times[i];
		const float t1 = channel.times[next];
		const float amount = t1 > t0 ? glm::clamp((time - t0) / (t1 - t0), 0.0f, 1.0f) : 0.0f;

		switch (channel.path)
		{
		case 0:
			channel.target->state.position = glm::mix(channel.translations[i], channel.translations[next], amount);
			break;
		case 1:
			channel.target->state.orientation = glm::slerp(channel.rotations[i], channel.rotations[next], amount);
			break;
		case 2:
			channel.target->state.scale = glm::mix(channel.scales[i], channel.scales[next], amount);
			break;
		default: break;
		}
	}

	for (fe::Object* node : nodes_)
		node->modelMatrixDirty = true;
	root_->modelMatrixDirty = true;

	ApplySkin();
}

void HandModel::ApplySkin()
{
	if (bones_.empty() || skinnedMeshes_.empty())
		return;

	const glm::mat4 rootInverse = glm::inverse(root_->GetModelMatrix());
	for (size_t i = 0; i < bones_.size(); ++i)
		skinMatrices_[i] = rootInverse * bones_[i]->GetModelMatrix() * inverseBindMatrices_[i];

	for (SkinnedMesh& skinnedMesh : skinnedMeshes_)
	{
		if (!skinnedMesh.mesh)
			continue;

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
				if (weight <= 0.0f || joint >= skinMatrices_.size())
					continue;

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
