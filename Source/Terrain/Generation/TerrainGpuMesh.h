#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\DirectX12\Command\Fence.h"
#include "Graphics\DirectX12\Pipeline\Pipeline.h"
#include "Graphics\DirectX12\Resource\Resource.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
#include "Terrain\Editing\TerrainSculpt.h"
#include "Terrain\Vegetation\TerrainVegetation.h"
#include "Terrain\Geometry\TerrainLod.h"
#include "Terrain\Geometry\TerrainChunks.h"
#include "Terrain\Geometry\TerrainMeshBuilder.h"
#include "Terrain\Material\TerrainMaterial.h"

namespace Engine
{
	/**
	 * @brief GPU-resident terrain grid and optional generated chunk/LOD indices for direct renderer use.
	 * @details Published in COMMON after compute completion; buffer reads on the direct queue use implicit promotion.
	 */
	struct TerrainGpuMeshData
	{
		/** @brief GPU record stride shared with TerrainTopologyTypes.hlsli and checked at CPU readback. */
		static constexpr std::uint32_t CHUNK_METADATA_STRIDE = 104;
		std::shared_ptr<DX12Resource> resource;
		D3D12_VERTEX_BUFFER_VIEW vertexBufferView{};
		D3D12_INDEX_BUFFER_VIEW indexBufferView{};
		std::uint32_t vertexCount = 0;
		std::uint32_t indexCount = 0;
		std::uint32_t gridWidth = 0;
		/** @brief Settings used to generate vertex positions and weights. */
		TerrainMeshSettings meshSettings;
		TerrainMaterialSettings materialSettings;
		/** @brief Conservative local bounds for the complete GPU terrain. */
		AABB localBounds{};
		/** @brief Applied view-independent LOD recipe for GPU draw preparation. */
		TerrainLodSettings lodSettings;
		std::shared_ptr<DX12Resource> chunkIndexResource;
		/** @brief Number of GPU chunk records, independent of CPU compatibility views. */
		std::uint32_t chunkCount = 0;
		/** @brief Per-chunk index views for CPU model compatibility, when available. */
		std::vector<D3D12_INDEX_BUFFER_VIEW> chunkIndexBufferViews;
		D3D12_INDEX_BUFFER_VIEW chunkDrawIndexBufferView{};
		/** @brief Immutable 104-byte GPU chunk records shared by generation and visibility shaders. */
		std::shared_ptr<const DX12Resource> chunkMetadataResource;
		/** @brief GPU height input retained independently of the generated vertex/index resource. */
		std::shared_ptr<const TerrainGpuHeightData> heights;
	};

	/** @brief Previous immutable grid and inclusive changed height rectangle for a partial mesh build. */
	struct TerrainGpuMeshUpdate
	{
		std::shared_ptr<const TerrainGpuMeshData> previous;
		TerrainSculptBounds changed;
	};

	class Heightmap;
	struct ModelResource;
	struct TerrainMeshSettings;
	struct TerrainMaterialSettings;
	enum class TerrainGenerationStage;
	struct TerrainGpuMetrics;

	/**
	 * @brief Builds the complete terrain grid and layer weights on an independent compute queue.
	 * @thread_safety Builds are serialized. Initialization and shutdown require external exclusion;
	 * the terrain worker must be joined before shutdown.
	 */
	class TerrainGpuMesh final
	{
	public:
		GE_DISABLE_COPY_AND_MOVE(TerrainGpuMesh);
		/** @brief Returns the shared terrain mesh compute backend. */
		static TerrainGpuMesh& instance();
		/** @brief Creates the pipeline and compute queue on the renderer device. */
		bool initialize(ID3D12Device& device);
		/** @brief Waits for submitted work before releasing GPU resources. */
		bool shutdown();
		/** @brief Reports whether the renderer initialized this backend, including a failed submission state. */
		bool isInitialized() const noexcept { return m_initialized.load(std::memory_order_acquire); }
		/** @brief Reports whether the optional deterministic vegetation candidate pipeline is available. */
		bool isVegetationAvailable() const noexcept { return m_vegetationAvailable.load(std::memory_order_acquire); }
		/**
		 * @brief Generates a GPU-resident grid and optionally reads back a compatibility model.
		 * @details GPU weights are authoritative, including narrow slope bands; the CPU snapshot retains them unchanged.
		 * When requested, a 64-byte vertex snapshot is read back; UVs, skinning defaults and indices are reconstructed.
		 * @param heights Canonical normalized height samples.
		 * @param mesh Validated terrain dimensions and UV repeats.
		 * @param material Validated automatic layer settings.
		 * @param destination CPU model, or bounds-only result when cpuSnapshot is false; replaced only on success.
		 * @param gpuDestination GPU buffers, replaced only on success.
		 * @param cancelled Optional cancellation flag; submitted work is drained before returning.
		 * @param stage Optional progress sink.
		 * @param metrics Optional accumulator for completed readbacks.
		 * @param gpuSamples Optional retained GPU heights matching the snapshot and height transform.
		 * @param cpuSnapshot Whether to read back the compatibility model.
		 * @param update Optional previous immutable mesh and exact changed-height bounds; incompatible inputs fail.
		 * @return True on success, false on logged failure or cancellation.
		 */
		bool generate(const Heightmap& heights, const TerrainMeshSettings& mesh,
			const TerrainMaterialSettings& material, ModelResource& destination,
			std::shared_ptr<TerrainGpuMeshData>& gpuDestination,
			const std::atomic<bool>* cancelled = nullptr, std::atomic<TerrainGenerationStage>* stage = nullptr,
			TerrainGpuMetrics* metrics = nullptr, const TerrainGpuHeightData* gpuSamples = nullptr,
			bool cpuSnapshot = true, const TerrainGpuMeshUpdate* update = nullptr);
		/**
		 * @brief Records noise and mesh generation on one compute queue before waiting for either readback.
		 * @param noise Noise recipe.
		 * @param mesh Terrain dimensions and height transform.
		 * @param material Automatic layer settings.
		 * @param heights CPU snapshot, replaced only on success.
		 * @param destination CPU model, or bounds-only result when cpuSnapshot is false; replaced only on success.
		 * @param gpuDestination GPU buffers, replaced only on success.
		 * @param cancelled Optional cancellation flag.
		 * @param stage Optional progress sink.
		 * @param metrics Optional accumulator for completed readbacks.
		 * @param cpuSnapshot Whether to read back the compatibility model.
		 * @return True on success, false on logged failure or cancellation.
		 */
		bool generateFromNoise(const TerrainNoiseSettings& noise, const TerrainMeshSettings& mesh,
			const TerrainMaterialSettings& material, Heightmap& heights, ModelResource& destination,
			std::shared_ptr<TerrainGpuMeshData>& gpuDestination, const std::atomic<bool>* cancelled = nullptr,
			std::atomic<TerrainGenerationStage>* stage = nullptr, TerrainGpuMetrics* metrics = nullptr,
			bool cpuSnapshot = true);
		/**
		 * @brief Generates a validated flat height grid and mesh on the compute queue.
		 * @param heights Flat CPU snapshot retained for queries and precision validation.
		 * @param mesh Terrain dimensions and height transform.
		 * @param material Automatic layer settings.
		 * @param destination CPU model, or bounds-only result when cpuSnapshot is false; replaced only on success.
		 * @param gpuDestination GPU buffers, replaced only on success.
		 * @param cancelled Optional cancellation flag.
		 * @param stage Optional progress sink.
		 * @param metrics Optional accumulator for completed readbacks.
		 * @param cpuSnapshot Whether to read back the compatibility model.
		 * @return True on success, false on logged failure or cancellation.
		 */
		bool generateFromFlat(const Heightmap& heights, const TerrainMeshSettings& mesh,
			const TerrainMaterialSettings& material, ModelResource& destination,
			std::shared_ptr<TerrainGpuMeshData>& gpuDestination, const std::atomic<bool>* cancelled = nullptr,
			std::atomic<TerrainGenerationStage>* stage = nullptr, TerrainGpuMetrics* metrics = nullptr,
			bool cpuSnapshot = true);
		/**
		 * @brief Generates chunk bounds, crack-free LODs and global draw indices on GPU.
		 * @details When requested, CPU chunk models mirror GPU topology for compatibility APIs.
		 * Outputs are replaced only after completed readback and validation.
		 * @param model Complete generated grid when cpuSnapshot is true, otherwise a bounds-only result.
		 * Replaced by chunk snapshots or a bounds-only result, respectively.
		 * @param gpu Matching unpublished GPU mesh, receives retained GPU index views.
		 * @param chunks Validated chunk settings.
		 * @param lod Validated LOD settings.
		 * @param metadata Receives row-major chunk bounds and coordinates.
		 * @param snapshot Receives LOD ranges matching the GPU index buffer and any requested CPU snapshot.
		 * @param cancelled Optional cancellation flag.
		 * @param metrics Optional readback metrics accumulator.
		 * @param cpuSnapshot Whether to read back indices and build compatibility chunk meshes.
		 * @return False on logged failure or cancellation.
		 */
		bool generateChunks(ModelResource& model, TerrainGpuMeshData& gpu,
			const TerrainChunkSettings& chunks, const TerrainLodSettings& lod,
			std::vector<TerrainChunk>& metadata, TerrainLodSnapshot& snapshot,
			const std::atomic<bool>* cancelled = nullptr, TerrainGpuMetrics* metrics = nullptr,
			bool cpuSnapshot = true);
		/**
		 * @brief Generates seeded surface candidates and height/slope filters them on the GPU.
		 * @param heights Authoritative normalized terrain samples.
		 * @param mesh Applied terrain dimensions and height transform.
		 * @param layer Enabled layer recipe.
		 * @param destination Candidates in stable candidate-index order, replaced only on success.
		 * @param cancelled Optional cancellation flag.
		 * @param metrics Optional accumulator for completed readbacks.
		 * @param gpuSamples Optional retained GPU heights matching the CPU height snapshot.
		 * @return False on validation, synchronization, readback, or cancellation failure.
		 */
		bool generateVegetationCandidates(const Heightmap& heights, const TerrainMeshSettings& mesh,
			const TerrainVegetationLayer& layer, std::vector<TerrainVegetationCandidate>& destination,
			const std::atomic<bool>* cancelled = nullptr, TerrainGpuMetrics* metrics = nullptr,
			const std::shared_ptr<const TerrainGpuHeightData>& gpuSamples = {});
		/**
		 * @brief Applies an ordered stroke on a private GPU height buffer and reads back its changed rectangle.
		 * @param source Valid normalized input heights.
		 * @param mesh Height transform and terrain dimensions.
		 * @param stroke Captured brush settings and ordered local-space stamp centers.
		 * @param destination Height snapshot, replaced only on success; may alias source.
		 * @param gpuDestination Matching GPU samples, replaced only on success.
		 * @param cancelled Optional cancellation flag, checked between submitted batches.
		 * @param stage Optional progress sink.
		 * @param metrics Optional readback metrics.
		 * @param changed Optional exact inclusive bounds of changed samples, empty when unchanged.
		 * @param gpuSource Optional immutable GPU copy of source with the same height transform.
		 * @return True on success, false on logged error or cancellation.
		 */
		bool sculpt(const Heightmap& source, const TerrainMeshSettings& mesh, const TerrainSculptStroke& stroke,
			Heightmap& destination, std::shared_ptr<const TerrainGpuHeightData>& gpuDestination,
			const std::atomic<bool>* cancelled = nullptr, std::atomic<TerrainGenerationStage>* stage = nullptr,
			TerrainGpuMetrics* metrics = nullptr, std::optional<TerrainSculptBounds>* changed = nullptr,
			const std::shared_ptr<const TerrainGpuHeightData>& gpuSource = {});
	private:
		TerrainGpuMesh() = default;
		bool drain();
		bool generateInternal(const Heightmap* heights, Heightmap* noiseHeights, const TerrainNoiseSettings* noise, bool flat,
			const TerrainMeshSettings& settings, const TerrainMaterialSettings& material, ModelResource& destination,
			std::shared_ptr<TerrainGpuMeshData>& gpuDestination, const std::atomic<bool>* cancelled,
			std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics,
			const TerrainGpuHeightData* gpuSamples, bool cpuSnapshot, const TerrainGpuMeshUpdate* update);
		Microsoft::WRL::ComPtr<ID3D12Device> m_device;
		DX12CommandQueue m_queue;
		DX12Fence m_fence;
		DX12CommandList m_commands;
		DX12ComputePipeline m_pipeline;
		DX12ComputePipeline m_chunkPipeline;
		DX12ComputePipeline m_indexPipeline;
		DX12ComputePipeline m_vegetationPipeline;
		DX12ComputePipeline m_sculptPipeline;
		DX12ComputePipeline m_sculptInfluencePipeline;
		DX12GpuProfiler m_noiseProfiler;
		DX12GpuProfiler m_meshProfiler;
		DX12GpuProfiler m_vegetationProfiler;
		bool m_noiseProfilingAvailable = false;
		bool m_meshProfilingAvailable = false;
		bool m_vegetationProfilingAvailable = false;
		std::shared_ptr<DX12Resource> m_output;
		std::shared_ptr<DX12Resource> m_input;
		std::shared_ptr<DX12Resource> m_previousInput;
		DX12Resource m_snapshot;
		std::shared_ptr<DX12Resource> m_chunkMetadata;
		std::shared_ptr<DX12Resource> m_chunkOutput;
		DX12UploadBuffer m_samples;
		DX12UploadBuffer m_axes;
		DX12UploadBuffer m_layers;
		DX12ReadbackBuffer m_readback;
		TerrainGpuNoiseRecording m_noise;
		DX12Resource m_vegetationOutput;
		DX12UploadBuffer m_vegetationInput;
		DX12ReadbackBuffer m_vegetationReadback;
		std::shared_ptr<DX12Resource> m_sculptOutput;
		DX12Resource m_sculptSnapshot;
		DX12Resource m_sculptInfluence;
		DX12UploadBuffer m_sculptUpload;
		DX12ReadbackBuffer m_sculptReadback;
		std::mutex m_mutex;
		std::atomic<bool> m_initialized{ false };
		std::atomic<bool> m_available{ false };
		std::atomic<bool> m_vegetationAvailable{ false };
		bool m_submitted = false;
		std::uint64_t m_pendingFence = 0;
	};
}
