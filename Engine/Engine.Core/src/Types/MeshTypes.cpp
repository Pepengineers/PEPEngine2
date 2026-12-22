// MeshTypes.cpp

#include <Engine.Core/Types/MeshTypes.h>

#include <cassert>

namespace Engine::Core
{
#pragma region SubMesh
	size_t SubMesh::GetVertexCount() const
	{
		return Vertices.size();
	}

	size_t SubMesh::GetIndexCount() const
	{
		return Indices.size();
	}

	bool SubMesh::HasIndices() const
	{
		return !Indices.empty();
	}
#pragma endregion SubMesh

#pragma region Mesh
	Mesh::Mesh(
		std::vector<SubMesh> subMeshes,
		const DirectX::BoundingBox& bounds,
		std::vector<MeshMaterial> materials, EmbeddedMeshTextures embeddedTextures)
		: _subMeshes(std::move(subMeshes)), _materials(std::move(materials)),
		  _embeddedTextures(std::move(embeddedTextures)), _bounds(bounds)
	{
	}

	size_t Mesh::GetSubMeshCount() const
	{
		return _subMeshes.size();
	}

	bool Mesh::IsEmpty() const
	{
		return _subMeshes.empty();
	}

	const DirectX::BoundingBox& Mesh::GetBounds() const
	{
		return _bounds;
	}

	const std::vector<SubMesh>& Mesh::GetSubMeshes() const
	{
		return _subMeshes;
	}

	const std::vector<MeshMaterial>& Mesh::GetMaterials() const
	{
		return _materials;
	}

	const Texture* Mesh::FindEmbeddedTexture(const std::filesystem::path& path) const
	{
		const auto it = _embeddedTextures.find(path);
		return it != _embeddedTextures.end() ? it->second.get() : nullptr;
	}

	bool Mesh::HasEmbeddedTexture(const std::filesystem::path& path) const
	{
		return _embeddedTextures.find(path) != _embeddedTextures.end();
	}
	
	const SubMesh& Mesh::GetSubMesh(const size_t subMeshIndex) const
	{
		assert(subMeshIndex < _subMeshes.size());
		return _subMeshes.at(subMeshIndex);
	}

	const MeshMaterial& Mesh::GetMaterial(const size_t materialIndex) const
	{
		assert(materialIndex < _materials.size());
		return _materials.at(materialIndex);
	}

#pragma endregion Mesh
}
