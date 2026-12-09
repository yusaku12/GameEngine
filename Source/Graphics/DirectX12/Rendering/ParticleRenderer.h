#pragma once

#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\DirectX12\Pipeline\Pipeline.h"
#include "Graphics\DirectX12\Resource\Resource.h"
#include "Graphics\DirectX12\Resource\Descriptor.h"
#include "Graphics\Effects\ParticleRenderSubmission.h"
#include "Graphics\Texture\TextureTypes.h"
#include "Assets\Model\ModelTypes.h"
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace Engine
{
	class DX12Device;
	class DX12Fence;
	class DX12Shader;
	class DX12GpuProfiler;
	struct ModelResource;

	/** @brief Depth resource, read-only DSV and bindless SRV index required by soft particles. */
	struct ParticleSceneDepth
	{
		DX12Resource* resource = nullptr;
		D3D12_CPU_DESCRIPTOR_HANDLE readOnlyDsv{};
		std::uint32_t srvIndex = 0;
		Matrix inverseViewProjection = Matrix::Identity;
	};

	/**
	 * @brief Uploads and renders sorted world-space particle billboards and trails.
	 * @thread_safety Render thread only. The submission queue is thread-safe.
	 */
	class ParticleRenderer
	{
	public:
		ParticleRenderer() = default;
		~ParticleRenderer() = default;
		GE_DISABLE_COPY_AND_MOVE(ParticleRenderer);

		/** @brief Connects frame buffers and command lists to the renderer device, fence and shared descriptor heaps. */
		bool initialize(DX12Device& device, const DX12Fence& fence,
			DX12ShaderVisibleDescriptorHeaps& descriptorHeaps);
		/** @brief Waits for any particle draw to finish before releasing its resources. */
		bool finalize();
		/** @brief Rebuilds the forward and deferred transparent pipelines transactionally. */
		bool rebuildPipeline(const DX12Shader& vertexShader,
			const DX12Shader& pixelShader, const DX12Shader& simulationShader,
			const DX12Shader& compactionShader, const DX12Shader& sortShader,
			const DX12Shader& sortedVertexShader, const DX12Shader& sortedPixelShader);
		/** @brief Records the current particle snapshot into the selected scene color target. */
		bool record(std::uint32_t frameIndex, const Matrix& viewProjection, const Matrix& inverseView,
			const Vector3& cameraPosition, const Vector3& cameraForward,
			D3D12_CPU_DESCRIPTOR_HANDLE colorTarget, D3D12_CPU_DESCRIPTOR_HANDLE depthTarget,
			const D3D12_VIEWPORT& viewport, const D3D12_RECT& scissor, DXGI_FORMAT targetFormat,
			bool enabled, DX12GpuProfiler* profiler = nullptr, std::uint64_t profileFrameId = 0,
			const ParticleSceneDepth* sceneDepth = nullptr, DX12Resource* sceneColor = nullptr);
		/** @brief Returns recorded direct batches and indirect submissions, including empty indirect draws. */
		std::size_t drawCount() const noexcept { return m_batches.size() + m_gpuEmitterDrawCount; }
		/** @brief Returns the number of independent ribbons in the last recorded pass. */
		std::size_t renderedRibbonCount() const noexcept { return m_renderedRibbons; }
		/** @brief Returns the closed particle command list, or nullptr if this frame had no particles. */
		ID3D12CommandList* getForExecution(std::uint32_t frameIndex) const noexcept;
		/** @brief Associates frame buffers and the command list with the submitted frame fence. */
		bool markSubmitted(std::uint32_t frameIndex, std::uint64_t fenceValue);

	private:
		enum class QuadGeometryKind : std::uint32_t { Ribbon = 2 };

		struct QuadInstance
		{
			Vector3 origin;
			QuadGeometryKind geometryKind = QuadGeometryKind::Ribbon;
			Vector3 rightOrEnd;
			float frameBlend = 0.0f;
			Vector3 upOrStartSide;
			Vector3 endSide = Vector3::Zero;
			Vector2 uvOffset = Vector2::Zero;
			Vector4 color;
			Vector4 endColor = Vector4::Zero;
			Vector4 uvBounds = Vector4(0, 0, 1, 1);
			Vector4 nextUvBounds = Vector4(0, 0, 1, 1);
			Vector4 bandRange = Vector4(0, 1, 0, 1);
			Vector2 bandScroll = Vector2::Zero;
			std::uint32_t widthOffset = 0, widthCount = 0, colorOffset = 0, colorCount = 0;
			std::array<std::uint32_t, 2> padding{};
		};
		struct MeshData;
		struct GpuEmitterBuffers
		{
			DX12Resource particles;
			DX12Resource drawData;
			DX12Resource trails;
		};
		struct RetiredGpuBuffer
		{
			std::unique_ptr<GpuEmitterBuffers> buffers;
			std::uint64_t fenceValue = 0;
		};
		struct GpuEmitterState
		{
			struct CurveVersion
			{
				std::vector<std::uint32_t> words;
				double remainingLifetime = 0.0;
				float maximumLifetime = 0.0f;
			};
			struct TrailVersion
			{
				ParticleBandAppearance appearance;
				double remainingLifetime = 0.0;
				float maximumLifetime = 0.0f;
				bool inUse = false;
			};
			std::unique_ptr<GpuEmitterBuffers> buffers;
			DX12Resource scheduler;
			std::vector<CurveVersion> curveVersions;
			std::vector<std::uint32_t> packedCurves;
			std::uint32_t birthCurveVersion = 0;
			std::vector<TrailVersion> trailVersions;
			std::uint32_t birthTrailVersion = 0;
			std::uint32_t capacity = 0;
			std::uint32_t particleLimit = 0;
			std::uint64_t lastFenceValue = 0;
			bool retired = false;
			bool needsClear = true;
			bool needsSchedulerClear = true;
			bool needsTrailClear = false;
			bool needsCompaction = true; // Simulation can advance while drawing is disabled.
			bool needsZeroTimeCleanup = false;
		};
		struct DrawBatch
		{
			std::uint32_t texture = 0;
			ParticleBlendMode blendMode = ParticleBlendMode::Alpha;
			std::uint32_t appearance = 0;
			float softDistance = 0.0f;
			std::array<std::uint32_t, 3> auxiliaryTextures{};
			std::uint32_t textureFlags = 0;
			float uvDistortion = 0.0f;
			float refractionPixels = 0.0f;
			std::uint32_t firstInstance = 0;
			std::uint32_t instanceCount = 0;
			float depth = 0.0f;
		};
		struct DrawItem
		{
			std::size_t index = 0;
			float depth = 0;
		};
		struct MeshVertex
		{
			Vector3 position;
			Vector2 uv;
		};
		struct MeshData
		{
			ModelHandle handle;
			std::shared_ptr<const ModelResource> source;
			std::vector<MeshVertex> vertices;
			std::unique_ptr<DX12UploadBuffer> vertexBuffer;
		};
		struct EmissionMesh
		{
			std::shared_ptr<const ModelResource> source;
			std::unique_ptr<DX12UploadBuffer> geometry;
			std::optional<DX12DescriptorAllocation> srv;
			std::uint32_t vertexCount = 0;
			std::uint32_t triangleCount = 0;
			std::uint32_t matrixOffset = 0;
			std::uint32_t maxBoneIndex = 0;
			std::uint64_t lastFenceValue = 0;
			bool hasWeights = false;
		};
		struct EmissionAreaFrame
		{
			DX12Resource tree;
			DX12ReadbackBuffer readback;
			std::optional<DX12DescriptorAllocation> uav;
			std::uint32_t capacity = 0;
			std::vector<std::uint64_t> emitters;
			std::uint64_t fenceValue = 0;
		};
		static constexpr std::uint32_t FRAME_COUNT = 2;
		static constexpr std::size_t MAX_RENDER_VERTICES = 1048576;
		static constexpr std::uint32_t QUAD_VERTEX_COUNT = 6;
		static constexpr std::size_t MAX_QUAD_INSTANCES = MAX_RENDER_VERTICES / QUAD_VERTEX_COUNT;

		bool ensureQuadInstanceCapacity(std::uint32_t frameIndex, std::size_t instanceCount);
		bool ensureSceneCopy(std::uint32_t frameIndex, const DX12Resource& source);
		bool ensureGpuEmitterBuffers(GpuEmitterState& state, std::uint32_t capacity, std::uint32_t frameIndex);
		bool ensureGpuTrailBuffer(GpuEmitterState& state);
		bool prepareGpuCurves(std::uint32_t frameIndex);
		bool updateGpuCurves(GpuEmitterState& state, const ParticleGpuEmitterSubmission& emitter, bool reset);
		bool updateGpuTrailStyles(GpuEmitterState& state, const ParticleGpuEmitterSubmission& emitter, bool reset);
		bool resolveTexture(const std::filesystem::path& path, TextureColorSpace colorSpace,
			std::uint32_t& texture, std::uint32_t* width = nullptr, std::uint32_t* height = nullptr);
		const MeshData* resolveMesh(const std::filesystem::path& path);
		EmissionMesh* resolveEmissionMesh(std::shared_ptr<const ModelResource> model);
		bool collectEmissionErrors(std::uint32_t frameIndex);
		bool prepareEmissionMeshes(std::uint32_t frameIndex);

		struct SortedFrame
		{
			DX12UploadBuffer upload;
			DX12Resource commands;
			DX12Resource count;
		};
		struct ParticleCommand
		{
			std::uint64_t geometry;
			std::array<std::uint32_t, 4> selection;
			std::uint64_t meshGeometry;
			D3D12_DRAW_ARGUMENTS draw;
			float depth;
			std::uint32_t ordinal;
		};
		struct ParticleMaterial
		{
			std::array<std::uint32_t, 4> textures;
			std::uint32_t appearance;
			float softness, distortion, refraction;
		};
		struct ParticleEmitterDraw
		{
			Matrix world;
			Vector4 sizeScale, orientation, scrollTiming, atlasInset;
			std::array<std::uint32_t, 4> flipbook, sequence;
			std::array<std::uint32_t, 4> mesh;
		};
		struct SortedEmitterRange
		{
			const GpuEmitterBuffers* buffers;
			std::uint32_t count, offset, material;
			std::uint32_t trailOffset, trailMaterial, trailStyle;
		};
		struct SortedTrailStyle
		{
			Vector2 uvOffset;
			std::uint32_t widthOffset, widthCount, colorOffset, colorCount;
			std::array<std::uint32_t, 2> padding{};
		};
		struct SortedTrailKey
		{
			Vector4 value;
			float position;
			std::array<float, 3> padding{};
		};
		struct SortedFlipbookFrame { std::uint32_t cell; float duration; };
		struct SortedStaging
		{
			std::vector<ParticleCommand> commands;
			std::vector<ParticleMaterial> materials;
			std::vector<ParticleEmitterDraw> emitters;
			std::vector<SortedEmitterRange> ranges;
			std::vector<SortedFlipbookFrame> frames;
			std::vector<SortedTrailStyle> trailStyles;
			std::vector<SortedTrailKey> trailKeys;
		};
		bool recordSorted(std::uint32_t frameIndex, DXGI_FORMAT format, const Matrix& viewProjection,
			std::span<const std::byte> depthConstants, const std::array<Vector4, 4>& camera,
			std::uint32_t white, std::uint32_t depth, std::uint32_t scene);
		DX12ComputePipeline m_sortPipeline;
		std::array<DX12GraphicsPipeline, 2> m_sortedPipelines;
		std::array<Microsoft::WRL::ComPtr<ID3D12CommandSignature>, 2> m_sortedSignatures;
		std::array<SortedFrame, FRAME_COUNT> m_sortedFrames;
		std::array<bool, FRAME_COUNT> m_frameUsesSort{};
		SortedStaging m_sortedStaging;

		DX12Device* m_device = nullptr;
		const DX12Fence* m_fence = nullptr;
		DX12ShaderVisibleDescriptorHeaps* m_descriptorHeaps = nullptr;
		std::optional<DX12DescriptorAllocation> m_particleSampler;
		std::uint32_t m_particleSamplerIndex = 0;
		static constexpr std::size_t BLEND_MODE_COUNT = 5;
		std::array<DX12GraphicsPipeline, BLEND_MODE_COUNT> m_forwardPipelines;
		std::array<DX12GraphicsPipeline, BLEND_MODE_COUNT> m_deferredPipelines;
		DX12ComputePipeline m_gpuSimulationPipeline;
		DX12ComputePipeline m_gpuCompactionPipeline;
		std::array<DX12CommandList, FRAME_COUNT> m_commandLists;
		std::array<DX12UploadBuffer, FRAME_COUNT> m_quadInstanceBuffers;
		std::array<DX12UploadBuffer, FRAME_COUNT> m_gpuSimulationSettings;
		std::array<DX12UploadBuffer, FRAME_COUNT> m_gpuCurveSettings;
		std::vector<std::uint32_t> m_curveBirthScratch;
		struct GpuCurveSnapshot
		{
			std::size_t firstWord = 0;
			std::size_t wordCount = 0;
			std::uint64_t offset = 0;
			std::uint32_t birthVersion = 0;
			std::uint32_t poseOffset = 0;
			std::uint32_t trailVersion = 0;
		};
		std::vector<std::uint32_t> m_curveSnapshotWords;
		std::vector<GpuCurveSnapshot> m_curveSnapshots;
		std::array<DX12Resource, FRAME_COUNT> m_sceneCopies;
		std::array<std::optional<DX12DescriptorAllocation>, FRAME_COUNT> m_sceneCopyViews;
		std::array<std::size_t, FRAME_COUNT> m_quadInstanceCapacities{};
		std::array<std::vector<const MeshData*>, FRAME_COUNT> m_usedMeshes;
		std::vector<std::unique_ptr<EmissionMesh>> m_emissionMeshes;
		std::vector<EmissionMesh*> m_emissionInputs;
		std::array<EmissionAreaFrame, FRAME_COUNT> m_emissionAreas;
		std::array<bool, FRAME_COUNT> m_frameRecorded{};
		std::array<bool, FRAME_COUNT> m_frameUsesQuadInstanceBuffer{};
		std::array<std::vector<std::uint64_t>, FRAME_COUNT> m_frameGpuEmitterIds;
		// Resized buffers may still be referenced by earlier dispatches in the same frame.
		std::array<std::vector<RetiredGpuBuffer>, FRAME_COUNT> m_frameRetiredGpuBuffers;
		std::vector<ParticleRenderRibbon> m_ribbons;
		std::vector<std::reference_wrapper<const ParticleGpuEmitterSubmission>> m_gpuEmitterSubmissions;
		std::vector<std::reference_wrapper<const ParticleGpuEmitterSubmission>> m_visibleGpuEmitters;
		std::vector<ParticleGpuEmitterBatch> m_gpuEmitterBatches;
		std::vector<std::uint64_t> m_removedGpuEmitters;
		std::vector<DrawItem> m_drawItems;
		std::vector<QuadInstance> m_quadInstances;
		std::vector<DrawBatch> m_batches;
		std::unordered_map<std::filesystem::path, TextureHandle> m_textureCache;
		std::unordered_map<std::filesystem::path, TextureHandle> m_linearTextureCache;
		std::array<std::unordered_map<std::filesystem::path, std::uint64_t>, 2> m_failedTextures;
		std::unordered_map<std::filesystem::path, MeshData> m_meshCache;
		std::unordered_map<std::filesystem::path, std::uint64_t> m_failedMeshes;
		std::unordered_map<std::uint64_t, std::unique_ptr<GpuEmitterState>> m_gpuEmitterStates;
		std::uint64_t m_frameNumber = 0;
		std::size_t m_renderedRibbons = 0;
		std::size_t m_gpuEmitterDrawCount = 0;
	};
}
