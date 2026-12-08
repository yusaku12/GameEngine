#include "Pch.h"
#include "Assets\Model\ModelManager.h"
#include "Components\Effects\ParticleEffectComponent.h"
#include "Core\GameObject\GameObjectManager.h"
#include "Core\Logging\Logger.h"
#include "Core\Scene\SceneManager.h"
#include "Core\System\GameSession.h"
#include "Generated\FlatBuffers\ParticleEffectComponent_generated.h"
#include "Graphics\DirectX12\Command\Fence.h"
#include "Graphics\DirectX12\Command\Queue.h"
#include "Graphics\DirectX12\Device\Device.h"
#include "Graphics\DirectX12\Rendering\ParticleRenderer.h"
#include "Graphics\Shader\Shader.h"
#include "Graphics\Texture\TextureManager.h"
#include <d3d12sdklayers.h>
#include <iostream>

namespace
{
	using namespace Engine;
	using Microsoft::WRL::ComPtr;

	void require(const bool condition, const char* message)
	{
		if (!condition)
		{
			std::cerr << message << '\n';
			std::abort();
		}
	}

	struct RenderTest
	{
		static constexpr UINT width = 64;
		static constexpr UINT height = 64;
		DX12Device device;
		DX12CommandQueue queue;
		DX12Fence fence;
		DX12ShaderVisibleDescriptorHeaps heaps;
		ParticleRenderer renderer;
		std::array<DX12Shader, 9> shaders;
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		ComPtr<ID3D12DescriptorHeap> dsvHeap;
		ComPtr<ID3D12Resource> color;
		ComPtr<ID3D12Resource> depth;
		ComPtr<ID3D12Resource> readback;
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
		std::uint64_t readbackSize = 0;
		std::uint32_t frame = 0;
		ComPtr<ID3D12InfoQueue> debugMessages;

		void initialize()
		{
			ComPtr<ID3D12Debug> debug;
			const bool debugAvailable = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
			DX12DeviceConfig config;
			config.enableDebugLayer = debugAvailable;
			config.enableGpuBasedValidation = debugAvailable;
			require(device.initialize(config), "device initialization failed");
			if (debugAvailable)
				require(SUCCEEDED(device.get()->QueryInterface(IID_PPV_ARGS(&debugMessages))), "debug queue failed");
			else
				std::cout << "D3D12 debug layer unavailable; running without GPU validation.\n";
			require(queue.initialize(*device.get(), DX12CommandQueueType::DIRECT), "queue initialization failed");
			require(fence.initialize(*device.get()), "fence initialization failed");
			require(heaps.initialize(*device.get(), fence), "descriptor heap initialization failed");
			require(TextureManager::instance().initialize(device, queue, fence, heaps), "texture initialization failed");
			require(renderer.initialize(device, fence, heaps), "particle renderer initialization failed");
			const std::array paths{
				"Assets\\Shaders\\Compiled\\Particles_vsMain_vs.cso",
				"Assets\\Shaders\\Compiled\\Particles_psMain_ps.cso",
				"Assets\\Shaders\\Compiled\\Particles_vsGpu_vs.cso",
				"Assets\\Shaders\\Compiled\\Particles_psGpu_ps.cso",
				"Assets\\Shaders\\Compiled\\Particles_csSimulate_cs.cso",
				"Assets\\Shaders\\Compiled\\Particles_csCompact_cs.cso",
				"Assets\\Shaders\\Compiled\\Particles_csSortParticles_cs.cso",
				"Assets\\Shaders\\Compiled\\Particles_vsSorted_vs.cso",
				"Assets\\Shaders\\Compiled\\Particles_psSorted_ps.cso",
			};
			for (std::size_t index = 0; index < shaders.size(); ++index)
				require(shaders[index].load({ paths[index] }), "particle shader loading failed");
			require(renderer.rebuildPipeline(shaders[0], shaders[1], shaders[2], shaders[3], shaders[4],
				shaders[5], shaders[6], shaders[7], shaders[8]), "particle pipeline initialization failed");

			D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
			heapDesc.NumDescriptors = 1;
			heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
			require(SUCCEEDED(device.get()->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap))), "RTV heap failed");
			heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
			require(SUCCEEDED(device.get()->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&dsvHeap))), "DSV heap failed");

			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			heap.CreationNodeMask = heap.VisibleNodeMask = 1;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			desc.Width = width;
			desc.Height = height;
			desc.DepthOrArraySize = desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
			D3D12_CLEAR_VALUE clear{};
			clear.Format = desc.Format;
			require(SUCCEEDED(device.get()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_RENDER_TARGET, &clear, IID_PPV_ARGS(&color))), "color target failed");
			device.get()->CreateRenderTargetView(color.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
			device.get()->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &readbackSize);
			desc.Format = DXGI_FORMAT_D32_FLOAT;
			desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
			clear = {};
			clear.Format = desc.Format;
			clear.DepthStencil.Depth = 1.0f;
			require(SUCCEEDED(device.get()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, IID_PPV_ARGS(&depth))), "depth target failed");
			device.get()->CreateDepthStencilView(depth.Get(), nullptr, dsvHeap->GetCPUDescriptorHandleForHeapStart());

			heap.Type = D3D12_HEAP_TYPE_READBACK;
			desc = {};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = readbackSize;
			desc.Height = 1;
			desc.DepthOrArraySize = desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			require(SUCCEEDED(device.get()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))), "readback buffer failed");
		}

		template<typename Record>
		void execute(Record record)
		{
			ComPtr<ID3D12CommandAllocator> allocator;
			ComPtr<ID3D12GraphicsCommandList> list;
			require(SUCCEEDED(device.get()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
				IID_PPV_ARGS(&allocator))), "command allocator failed");
			require(SUCCEEDED(device.get()->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
				nullptr, IID_PPV_ARGS(&list))), "command list failed");
			record(*list.Get());
			require(SUCCEEDED(list->Close()), "command list close failed");
			ID3D12CommandList* lists[]{ list.Get() };
			require(queue.execute(lists), "command execution failed");
			const auto value = fence.signal(*queue.get());
			require(value != 0 && fence.waitOnCpu(value), "command fence failed");
		}

		std::vector<std::uint8_t> draw()
		{
			const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
			const auto dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
			execute([&](ID3D12GraphicsCommandList& list)
				{
					const float clear[4]{};
					list.ClearRenderTargetView(rtv, clear, 0, nullptr);
					list.ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
				});
			const D3D12_VIEWPORT viewport{ 0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1 };
			const D3D12_RECT scissor{ 0, 0, width, height };
			require(renderer.record(frame, Matrix::Identity, Matrix::Identity, Vector3::Zero, Vector3::UnitZ,
				rtv, dsv, viewport, scissor, DXGI_FORMAT_R8G8B8A8_UNORM, true), "particle recording failed");
			ID3D12CommandList* list = renderer.getForExecution(frame);
			require(list != nullptr && queue.execute(std::span(&list, 1)), "particle execution failed");
			const auto value = fence.signal(*queue.get());
			require(value != 0 && renderer.markSubmitted(frame, value) && fence.waitOnCpu(value), "particle fence failed");
			frame = (frame + 1) % 2;
			execute([&](ID3D12GraphicsCommandList& copy)
				{
					D3D12_RESOURCE_BARRIER barrier{};
					barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					barrier.Transition = { color.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
					copy.ResourceBarrier(1, &barrier);
					D3D12_TEXTURE_COPY_LOCATION destination{};
					destination.pResource = readback.Get();
					destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
					destination.PlacedFootprint = footprint;
					D3D12_TEXTURE_COPY_LOCATION source{};
					source.pResource = color.Get();
					source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
					copy.CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
					std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
					copy.ResourceBarrier(1, &barrier);
				});
			void* data = nullptr;
			const D3D12_RANGE range{ 0, static_cast<SIZE_T>(readbackSize) };
			require(SUCCEEDED(readback->Map(0, &range, &data)), "readback map failed");
			const auto* pixels = static_cast<const std::uint8_t*>(data);
			std::vector<std::uint8_t> result;
			result.reserve(width * height * 4);
			for (UINT row = 0; row < height; ++row)
				result.insert(result.end(), pixels + row * footprint.Footprint.RowPitch,
					pixels + row * footprint.Footprint.RowPitch + width * 4);
			const D3D12_RANGE written{ 0, 0 };
			readback->Unmap(0, &written);
			return result;
		}

		void finalize()
		{
			require(renderer.finalize(), "particle renderer finalization failed");
			require(TextureManager::instance().finalize(), "texture finalization failed");
			require(heaps.finalize(), "descriptor heap finalization failed");
			if (debugMessages)
			{
				const auto count = debugMessages->GetNumStoredMessagesAllowedByRetrievalFilter();
				for (std::uint64_t index = 0; index < count; ++index)
				{
					SIZE_T bytes = 0;
					require(SUCCEEDED(debugMessages->GetMessage(index, nullptr, &bytes)), "debug message size failed");
					std::vector<std::byte> storage(bytes);
					auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
					require(SUCCEEDED(debugMessages->GetMessage(index, message, &bytes)), "debug message read failed");
					if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION
						|| message->Severity == D3D12_MESSAGE_SEVERITY_ERROR)
					{
						std::cerr << "D3D12 validation: " << message->pDescription << '\n';
						std::abort();
					}
				}
			}
			debugMessages.Reset();
			readback.Reset();
			depth.Reset();
			color.Reset();
			dsvHeap.Reset();
			rtvHeap.Reset();
			fence.finalize();
			queue.finalize();
			device.finalize();
		}
	};

	std::vector<ParticleGpuEmitterSubmission> makeSteps(const std::uint64_t id, const int scenario)
	{
		ParticleGpuEmitterSubmission step;
		step.id = id;
		step.settings.maxParticles = 4;
		step.settings.emissionRate = 0;
		step.settings.burstCount = 1;
		step.settings.lifetimeMin = step.settings.lifetimeMax = 2;
		step.settings.speedMin = step.settings.speedMax = 0.3f;
		step.settings.direction = Vector3::UnitX;
		step.settings.spreadAngleDegrees = 0;
		step.settings.gravity = Vector3::Zero;
		step.settings.startSize = step.settings.endSize = 0.4f;
		step.settings.startColor = step.settings.endColor = Vector4::One;
		step.settings.initialRotationMin = step.settings.initialRotationMax = 0;
		step.settings.trailEnabled = scenario == 3 || scenario == 5 || scenario == 6;
		step.settings.trailMinDistance = 0.001f;
		step.settings.curves.color = { { 0, Vector4(1, 0, 0, 1) }, { 1, Vector4(1, 1, 0, 1) } };
		step.worldMatrix = Matrix::CreateTranslation(0, 0, 0.5f);
		step.deltaTime = 0.1f;
		step.emission.activeTime = 0.1f;
		step.emission.initial = true;
		step.emission.endPhase = 0.1;
		step.clear = true;
		step.spawnSeed = 17;
		std::vector<ParticleGpuEmitterSubmission> steps{ step };
		step.clear = false;
		step.emission.initial = false;
		step.emission.phase = 0.1;
		step.emission.endPhase = 0.2;
		step.spawnSeed = 18;
		step.settings.curves.color = { { 0, Vector4(0, 1, 0, 1) }, { 1, Vector4(0, 1, 1, 1) } };
		if (scenario == 1 || scenario == 5)
		{
			step.settings.maxParticles = 8;
			step.emission.initial = true;
		}
		if (scenario == 2 || scenario == 6)
		{
			step.clear = true;
			step.emission.initial = true;
		}
		steps.push_back(step);
		step.clear = false;
		step.emission.initial = true;
		step.emission.phase = 0.2;
		step.emission.endPhase = 0.3;
		step.spawnSeed = 19;
		steps.push_back(step);
		if (scenario == 4)
		{
			step.deltaTime = 0;
			step.emission = {};
			steps.push_back(step);
		}
		return steps;
	}

	void testRibbonRendering(RenderTest& test)
	{
		auto& queue = ParticleRenderSubmissionQueue::instance();
		queue.clear();
		ParticleRenderRibbon ribbon;
		ribbon.points = {
			{ Vector3(-0.7f, 0.0f, 0.25f), Vector4(0, 1, 0, 1), 0.15f },
			{ Vector3(0.7f, 0.0f, 0.25f), Vector4(0, 1, 0, 1), 0.15f },
		};
		const auto submitRibbon = [&]()
			{
				require(queue.submitRibbons(std::span(&ribbon, 1)), "ribbon submission failed");
			};
		submitRibbon();
		const auto ribbonImage = test.draw();
		auto particle = makeSteps(9001, 0).front();
		particle.settings.speedMin = particle.settings.speedMax = 0.0f;
		require(queue.submitGpuEmitter(particle), "ribbon test GPU submission failed");
		const auto particleImage = test.draw();
		submitRibbon();
		require(queue.submitGpuEmitter(particle), "mixed ribbon GPU submission failed");
		const auto mixedImage = test.draw();
		for (auto& point : ribbon.points)
			point.position.z = 0.75f;
		submitRibbon();
		require(queue.submitGpuEmitter(particle), "rear ribbon GPU submission failed");
		const auto rearImage = test.draw();
		std::size_t overlap = 0;
		std::size_t particleOnly = 0;
		std::size_t rearOverlap = 0;
		for (std::size_t index = 0; index < mixedImage.size(); index += 4)
		{
			if (ribbonImage[index + 1] > 200 && particleImage[index] > 20)
			{
				++overlap;
				require(std::abs(static_cast<int>(mixedImage[index + 1]) - ribbonImage[index + 1]) <= 2
					&& mixedImage[index] <= 2, "front ribbon was not sorted over GPU particles");
			}
			else if (ribbonImage[index + 1] == 0 && particleImage[index] > 20 && mixedImage[index] > 20)
				++particleOnly;
			if (ribbonImage[index + 1] > 200 && particleImage[index] > 250)
			{
				++rearOverlap;
				require(rearImage[index] > 245 && rearImage[index + 1] < 10,
					"rear ribbon was not sorted behind GPU particles");
			}
		}
		require(overlap > 0 && particleOnly > 0 && rearOverlap > 0,
			"ribbon and GPU particle image coverage was insufficient");
		queue.removeGpuEmitter(particle.id);
		queue.clear();
	}

	void testGpuMeshRendering(RenderTest& test)
	{
		auto& queue = ParticleRenderSubmissionQueue::instance();
		queue.clear();
		const std::filesystem::path path = L"particle-gpu-render-test.model";
		ModelResource model;
		MeshResource mesh;
		mesh.vertices.resize(3);
		mesh.vertices[0].position = Vector3(-0.5f, -0.5f, 0.0f);
		mesh.vertices[1].position = Vector3(0.0f, 0.5f, 0.0f);
		mesh.vertices[2].position = Vector3(0.5f, -0.5f, 0.0f);
		mesh.indices = { 0, 1, 2 };
		model.meshes.push_back(std::move(mesh));
		const ModelHandle handle = ModelManager::instance().create(std::move(model), path);
		require(handle.isValid(), "GPU mesh test model registration failed");
		auto particle = makeSteps(9002, 0).front();
		particle.settings.speedMin = particle.settings.speedMax = 0.0f;
		particle.settings.meshPath = path;
		require(queue.submitGpuEmitter(particle), "GPU mesh test submission failed");
		const auto image = test.draw();
		require(std::any_of(image.begin(), image.end(), [](const auto value) { return value != 0; }),
			"GPU mesh particle image was empty");
		queue.removeGpuEmitter(particle.id);
		queue.clear();
		ModelManager::instance().unload(handle);
	}

	std::vector<ParticleGpuEmitterBatch> consumeUpdates()
	{
		std::vector<ParticleRenderRibbon> ribbons;
		std::vector<ParticleGpuEmitterBatch> batches;
		std::vector<std::uint64_t> removed;
		ParticleRenderSubmissionQueue::instance().consume(ribbons, batches, removed);
		require(ribbons.empty(), "unexpected ribbon submission");
		return batches;
	}

	void testGpuOnlyPlayback()
	{
		auto& queue = ParticleRenderSubmissionQueue::instance();
		auto& session = GameSession::instance();
		queue.clear();
		session.initialize(ExecutionMode::Runtime);
		GameObjectManager manager;
		auto* object = manager.create("GPU-only particle test");
		require(object != nullptr, "GPU-only object creation failed");
		auto* effect = object->addComponent<ParticleEffectComponent>();
		require(effect != nullptr, "GPU-only component creation failed");
		auto settings = effect->settings();
		settings.playOnAwake = false;
		settings.seed = 12345;
		settings.looping = true;
		require(effect->setSettings(settings), "GPU-only settings rejected");
		std::vector<std::uint8_t> payload;
		require(effect->serializePayload(payload), "particle payload serialization failed");
		require(Serialization::GetParticleEffectComponentPayload(payload.data())->simulation_backend() == 1,
			"particle payload did not save the GPU backend");
		auto* table = flatbuffers::GetMutableRoot<flatbuffers::Table>(payload.data());
		queue.setGpuSortingSupported(false);
		for (const std::uint8_t backend : { std::uint8_t{0}, std::uint8_t{1} })
		{
			require(table->SetField<std::uint8_t>(
				Serialization::ParticleEffectComponentPayload::VT_SIMULATION_BACKEND, backend),
				"could not modify legacy backend field");
			require(effect->deserializePayload(effect->getPayloadVersion(), payload)
				&& effect->settings().seed == settings.seed,
				"legacy particle payload failed to load before renderer initialization");
		}
		require(table->SetField<std::uint8_t>(
			Serialization::ParticleEffectComponentPayload::VT_SIMULATION_BACKEND, 2),
			"could not modify invalid backend field");
		require(!effect->deserializePayload(effect->getPayloadVersion(), payload)
			&& effect->settings().seed == settings.seed, "invalid legacy backend was accepted");
		require(table->SetField<std::uint8_t>(
			Serialization::ParticleEffectComponentPayload::VT_SIMULATION_BACKEND, 0)
			&& effect->deserializePayload(effect->getPayloadVersion(), payload),
			"legacy CPU settings could not be restored");
		const auto vtableOffset = static_cast<std::size_t>(table->GetVTable() - payload.data());
		flatbuffers::WriteScalar<flatbuffers::voffset_t>(payload.data() + vtableOffset
			+ Serialization::ParticleEffectComponentPayload::VT_SIMULATION_BACKEND, 0);
		require(!table->CheckField(Serialization::ParticleEffectComponentPayload::VT_SIMULATION_BACKEND)
			&& effect->deserializePayload(effect->getPayloadVersion(), payload)
			&& effect->settings().seed == settings.seed,
			"legacy payload with omitted CPU backend failed to load");
		manager.update(0.0f);
		require(!effect->play(), "GPU-unavailable playback unexpectedly started");
		require(consumeUpdates().empty(), "GPU-unavailable playback submitted particles");
		queue.setGpuSortingSupported(true);
		require(effect->play(), "legacy CPU settings did not start GPU playback");
		manager.lateUpdate(0.1f);
		auto batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.front().settings.seed == settings.seed,
			"legacy CPU settings did not submit to GPU");
		queue.setGpuSortingSupported(false);
		manager.lateUpdate(0.1f);
		require(!effect->isAlive() && consumeUpdates().empty(), "GPU loss did not stop playback");
		queue.setGpuSortingSupported(true);
		require(effect->play(), "GPU playback did not recover");
		ParticleGpuEmitterSubmission filler;
		filler.id = UINT64_MAX;
		for (std::size_t index = 0; index + 1 < ParticleRenderSubmissionQueue::MAX_PENDING_GPU_UPDATES; ++index)
			require(queue.submitGpuEmitter(filler), "playback queue failure setup failed");
		manager.lateUpdate(0.1f);
		manager.lateUpdate(0.1f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.front().id == UINT64_MAX && !effect->isAlive(),
			"failed GPU playback retained pending updates");
		manager.lateUpdate(0.1f);
		require(consumeUpdates().empty(), "failed playback restarted without an explicit play");
		session.initialize(ExecutionMode::Editor);
		session.setParticlePreviewSelection(object->getGUID());
		require(effect->startPreview(), "legacy CPU settings did not start GPU preview");
		manager.submitRenderData(0.1f);
		require(!consumeUpdates().empty(), "legacy CPU settings did not submit GPU preview updates");
		effect->stopPreview();
		manager.clear();
		queue.clear();
	}

	void testPrewarm()
	{
		auto& queue = ParticleRenderSubmissionQueue::instance();
		queue.clear();
		GameSession::instance().initialize(ExecutionMode::Runtime);
		GameObjectManager manager;
		auto* object = manager.create("GPU prewarm test");
		require(object != nullptr, "game object creation failed");
		auto* effect = object->addComponent<ParticleEffectComponent>();
		require(effect != nullptr, "particle component creation failed");
		auto settings = effect->settings();
		settings.prewarm = true;
		settings.looping = true;
		settings.duration = 0.5f;
		settings.startDelay = 0.2f;
		settings.simulationSpeed = 0.5f;
		settings.distancePerParticle = 0.1f;
		settings.localSpace = false;
		settings.playOnAwake = false;
		require(effect->setSettings(settings), "prewarm settings rejected");
		object->getTransform()->setPosition(Vector3(1, 0, 0));
		manager.update(0.0f);
		require(effect->play(), "prewarm playback failed");
		manager.lateUpdate(0.1f);
		auto batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 16, "prewarm step limit failed");
		for (const auto& update : batches[0].updates)
			require(!update.visible && update.deltaTime == 1.0f / 60.0f
				&& update.worldMatrix.Translation() == Vector3(1, 0, 0)
				&& update.motion.distance == 0.0f, "prewarm step was not fixed and hidden");
		const auto emitterId = batches[0].updates.front().id;
		effect->setEnabled(false);
		manager.lateUpdate(1.0f);
		require(consumeUpdates().empty(), "disabled prewarm advanced");
		effect->setEnabled(true);
		manager.update(0.0f);
		effect->setPaused(true);
		manager.lateUpdate(1.0f);
		require(consumeUpdates().empty(), "paused prewarm advanced");
		effect->setPaused(false);
		object->getTransform()->setPosition(Vector3(2, 0, 0));
		manager.lateUpdate(0.1f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 15, "prewarm completion failed");
		require(batches[0].updates.front().id == emitterId, "disabled prewarm lost its GPU state");
		for (std::size_t index = 0; index + 1 < batches[0].updates.size(); ++index)
			require(!batches[0].updates[index].visible
				&& batches[0].updates[index].worldMatrix.Translation() == Vector3(1, 0, 0),
				"prewarm transform changed");
		require(!batches[0].updates.back().visible && batches[0].updates.back().deltaTime == 0.0f,
			"prewarm delay did not start hidden");
		effect->setEnabled(false);
		manager.lateUpdate(1.0f);
		require(consumeUpdates().empty(), "disabled delay advanced");
		effect->setEnabled(true);
		manager.update(0.0f);
		manager.lateUpdate(0.2f);
		batches = consumeUpdates();
		require(batches.size() == 1 && !batches[0].updates.back().visible
			&& batches[0].updates.back().deltaTime == 0.0f
			&& batches[0].updates.back().id == emitterId, "delay did not freeze particles");
		object->getTransform()->setPosition(Vector3(3, 0, 0));
		manager.lateUpdate(0.3f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.back().visible
			&& std::abs(batches[0].updates.back().deltaTime - 0.05f) < 1e-6f
			&& std::abs(batches[0].updates.back().motion.distance - (1.0f / 3.0f)) < 1e-5f,
			"delay boundary did not clip simulation and emitter movement");
		settings.simulationSpeed = 0.0f;
		settings.startDelay = 0.0f;
		require(effect->setSettings(settings) && effect->play(), "zero-speed prewarm setup failed");
		manager.lateUpdate(0.1f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 16
			&& batches[0].updates.front().deltaTime == 1.0f / 60.0f,
			"simulation speed stopped prewarm");
		effect->stop();
		manager.lateUpdate(0.1f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.back().clear
			&& batches[0].updates.back().deltaTime == 0.0f, "stop did not clear prewarm");

		require(effect->play(), "prewarm restart failed");
		manager.lateUpdate(0.1f);
		settings.emissionRate += 1.0f;
		require(effect->setSettings(settings), "prewarm settings change failed");
		manager.lateUpdate(0.1f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.back().clear
			&& !effect->isAlive(), "settings change did not interrupt prewarm");

		require(effect->play(), "prewarm failure setup failed");
		ParticleGpuEmitterSubmission filler;
		filler.id = UINT64_MAX;
		for (std::size_t index = 0; index + 1 < ParticleRenderSubmissionQueue::MAX_PENDING_GPU_UPDATES; ++index)
			require(queue.submitGpuEmitter(filler), "prewarm queue failure setup failed");
		manager.lateUpdate(0.1f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.front().id == UINT64_MAX && !effect->isAlive(),
			"failed prewarm retained partial updates");

		require(effect->play(), "destruction test setup failed");
		manager.lateUpdate(0.1f);
		batches = consumeUpdates();
		require(batches.size() == 1, "destruction test submission failed");
		const auto destroyedId = batches[0].updates.front().id;
		effect->setEnabled(false);
		manager.clear();
		std::vector<ParticleRenderRibbon> ribbons;
		std::vector<std::uint64_t> removed;
		queue.consume(ribbons, batches, removed);
		require(std::find(removed.begin(), removed.end(), destroyedId) != removed.end(),
			"disabled prewarm state was not released on destruction");
		queue.clear();
		GameSession::instance().initialize(ExecutionMode::Editor);
	}

	void testPausedStep()
	{
		auto& queue = ParticleRenderSubmissionQueue::instance();
		auto& session = GameSession::instance();
		auto& scenes = SceneManager::instance();
		auto* scene = scenes.createScene("Paused particle step test");
		require(scene != nullptr && scenes.setActiveScene(scene), "step test scene setup failed");
		require(session.play(), "step test session failed to start");
		GameObjectManager manager;
		auto* object = manager.create("Paused particle step");
		require(object != nullptr, "step test object creation failed");
		auto* effect = object->addComponent<ParticleEffectComponent>();
		require(effect != nullptr, "step test component creation failed");
		auto settings = effect->settings();
		settings.prewarm = true;
		settings.looping = true;
		settings.duration = 0.5f;
		settings.playOnAwake = false;
		require(effect->setSettings(settings), "step test settings rejected");
		manager.update(0.0f);
		require(effect->play() && session.setPaused(true), "step test pause failed");
		manager.lateUpdate(0.1f);
		auto batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 16
			&& batches[0].updates.front().deltaTime == 1.0f / 60.0f,
			"paused single-step did not advance GPU prewarm");
		effect->submitRenderData();
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.back().deltaTime == 0.0f
			&& !batches[0].updates.back().visible, "paused rendering advanced prewarm");
		manager.lateUpdate(0.1f);
		consumeUpdates();
		manager.lateUpdate(0.1f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.back().visible
			&& batches[0].updates.back().deltaTime == 0.1f,
			"paused single-step did not advance normal GPU simulation");
		manager.clear();
		require(session.stop(), "step test session failed to stop");
		scenes.shutdown();
		queue.clear();
	}

	void testGpuPreview()
	{
		constexpr float step = 1.0f / 60.0f;
		auto& queue = ParticleRenderSubmissionQueue::instance();
		auto& session = GameSession::instance();
		session.initialize(ExecutionMode::Editor);
		queue.clear();
		GameObjectManager manager;
		auto* object = manager.create("GPU preview test");
		require(object != nullptr, "preview object creation failed");
		auto* effect = object->addComponent<ParticleEffectComponent>();
		require(effect != nullptr, "preview component creation failed");
		auto settings = effect->settings();
		settings.looping = true;
		settings.duration = 0.5f;
		settings.simulationSpeed = 0.5f;
		settings.distancePerParticle = 0.1f;
		settings.inheritVelocity = 1.0f;
		settings.localSpace = false;
		settings.playOnAwake = false;
		require(effect->setSettings(settings) && effect->setPreviewSpeed(2.0f), "preview setup failed");
		manager.update(0.0f);
		require(effect->startPreview(), "preview start failed");
		session.setParticlePreviewSelection(object->getGUID());
		manager.submitRenderData(4 * step);
		auto batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 5
			&& batches[0].updates.front().clear && batches[0].updates.back().deltaTime == 0.0f,
			"preview did not submit fixed GPU steps");
		const auto emitterId = batches[0].updates.front().id;
		object->getTransform()->setPosition(Vector3(1, 0, 0));
		manager.submitRenderData(4 * step);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 5, "moving preview steps missing");
		float distance = 0.0f;
		for (std::size_t index = 0; index < 4; ++index)
		{
			const auto& update = batches[0].updates[index];
			distance += update.motion.distance;
			require(std::abs(update.motion.distance - 0.25f) < 1e-6f
				&& std::abs(update.motion.segmentStartOffset.x - (-1.0f + 0.25f * index)) < 1e-6f
				&& update.motion.simulationVelocity.x > 0.0f, "preview motion was not distributed across steps");
		}
		require(std::abs(distance - 1.0f) < 1e-6f, "preview lost emitter movement");
		effect->setEnabled(false);
		manager.submitRenderData(1.0f);
		require(consumeUpdates().empty(), "disabled preview advanced");
		effect->setEnabled(true);
		manager.update(0.0f);
		manager.submitRenderData(4 * step);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.front().id == emitterId
			&& batches[0].updates.front().motion.distance == 0.0f,
			"disabled preview lost its GPU state or retained stale motion");
		session.setParticlePreviewSelection({});
		manager.submitRenderData(1.0f);
		require(consumeUpdates().empty(), "deselected preview advanced");
		object->getTransform()->setPosition(Vector3(5, 0, 0));
		session.setParticlePreviewSelection(object->getGUID());
		manager.submitRenderData(4 * step);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.front().id == emitterId
			&& batches[0].updates.front().motion.distance == 0.0f, "reselected preview did not resume safely");
		require(effect->setPreviewPaused(true), "preview pause failed");
		session.setParticlePreviewSelection({});
		require(effect->stepPreview(), "unselected preview step failed");
		batches = consumeUpdates();
		require(batches.size() == 1 && !batches[0].updates.back().visible,
			"unselected preview step was visible");
		session.setParticlePreviewSelection(object->getGUID());
		require(effect->stepPreview(), "preview step failed");
		manager.submitRenderData(1.0f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 2
			&& batches[0].updates.front().deltaTime == step && batches[0].updates.back().deltaTime == 0.0f,
			"paused preview did not step exactly once");
		require(effect->seekPreview(0.5f), "preview seek failed");
		manager.submitRenderData(0.0f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 17
			&& batches[0].updates.front().clear, "preview seek was not limited to 16 steps");
		object->getTransform()->setPosition(Vector3(9, 0, 0));
		manager.submitRenderData(0.0f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 15
			&& batches[0].updates.front().worldMatrix.Translation() == Vector3(5, 0, 0)
			&& batches[0].updates.front().motion.distance == 0.0f
			&& batches[0].updates.back().worldMatrix.Translation() == Vector3(9, 0, 0),
			"seek did not retain its fixed simulation transform");
		require(effect->stepPreview(), "completed seek did not remain paused");
		require(effect->seekPreview(0.0f), "zero-time seek failed");
		effect->submitRenderData();
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 1
			&& batches[0].updates.front().clear && batches[0].updates.front().deltaTime == 0.0f,
			"zero-time seek did not clear the GPU preview");
		effect->stopPreview();
		require(consumeUpdates().empty(), "preview stop retained pending GPU steps");

		require(effect->seekPreview(0.5f), "interrupted seek setup failed");
		manager.submitRenderData(0.0f);
		settings.emissionRate += 1.0f;
		require(effect->setSettings(settings), "seek settings change failed");
		require(effect->stepPreview(), "settings change did not stop seeking");
		effect->stopPreview();
		require(consumeUpdates().empty(), "interrupted seek retained pending steps after stop");

		settings.prewarm = true;
		settings.startDelay = 0.1f;
		require(effect->setSettings(settings) && effect->seekPreview(0.1f), "prewarmed seek setup failed");
		manager.submitRenderData(0.0f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 16
			&& !batches[0].updates.back().visible, "preview prewarm was not hidden");
		manager.submitRenderData(0.0f);
		batches = consumeUpdates();
		require(batches.size() == 1 && !batches[0].updates.back().visible,
			"preview prewarm delay was not hidden");
		manager.submitRenderData(0.0f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.back().visible,
			"preview seek did not finish its prewarm delay");
		effect->stopPreview();
		queue.clear();
		settings.prewarm = false;
		settings.startDelay = 0.0f;
		settings.simulationSpeed = 4.0f;
		require(effect->setSettings(settings) && effect->setPreviewSpeed(4.0f) && effect->startPreview(),
			"maximum speed preview setup failed");
		manager.submitRenderData(0.25f);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.size() == 240,
			"maximum preview speed did not submit all fixed steps");
		effect->stopPreview();
		settings.simulationSpeed = 0.0f;
		require(effect->setSettings(settings) && effect->startPreview() && effect->setPreviewPaused(true)
			&& effect->stepPreview(), "zero-speed preview step failed");
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.back().deltaTime == step,
			"preview step was scaled by simulation speed");
		effect->stopPreview();
		settings.simulationSpeed = 1.0f;
		settings.looping = false;
		settings.duration = 0.02f;
		settings.burstCount = 1;
		settings.clearOnStop = false;
		require(effect->setSettings(settings) && effect->setPreviewSpeed(1.0f) && effect->startPreview(),
			"preview lifetime setup failed");
		manager.submitRenderData(0.1f);
		batches = consumeUpdates();
		require(batches.size() == 1 && effect->isAlive() && !effect->isPlaying(),
			"GPU preview did not retain conservative particle lifetime");
		effect->stopPreview();
		settings.looping = true;
		settings.duration = 0.5f;
		settings.simulationSpeed = 0.5f;
		require(effect->setPreviewSpeed(2.0f), "preview speed reset failed");
		require(effect->setSettings(settings) && effect->startPreview(), "preview failure setup failed");
		ParticleGpuEmitterSubmission filler;
		filler.id = UINT64_MAX;
		for (std::size_t index = 0; index + 1 < ParticleRenderSubmissionQueue::MAX_PENDING_GPU_UPDATES; ++index)
			require(queue.submitGpuEmitter(filler), "preview queue failure setup failed");
		manager.submitRenderData(4 * step);
		batches = consumeUpdates();
		require(batches.size() == 1 && batches[0].updates.front().id == UINT64_MAX && !effect->isAlive(),
			"failed preview retained partial GPU updates");
		queue.clear();
		queue.setGpuSortingSupported(false);
		settings.blendMode = ParticleBlendMode::Alpha;
		require(effect->setSettings(settings) && !effect->startPreview() && !effect->play(),
			"unavailable GPU playback unexpectedly started");
		manager.submitRenderData(4 * step);
		require(consumeUpdates().empty() && !effect->isAlive(), "unavailable GPU produced particle updates");
		queue.setGpuSortingSupported(true);
		require(effect->startPreview(), "preview did not recover after GPU became available");
		manager.submitRenderData(4 * step);
		require(!consumeUpdates().empty(), "recovered preview produced no GPU updates");
		queue.setGpuSortingSupported(false);
		manager.submitRenderData(4 * step);
		require(consumeUpdates().empty() && !effect->isAlive() && !effect->setPreviewPaused(true),
			"preview continued after GPU became unavailable");
		queue.setGpuSortingSupported(true);
		manager.clear();
		queue.clear();
	}

	void testGpuPreviewImage(RenderTest& test)
	{
		constexpr float step = 1.0f / 60.0f;
		auto& queue = ParticleRenderSubmissionQueue::instance();
		queue.clear();
		GameObjectManager manager;
		auto* object = manager.create("GPU preview image test");
		require(object != nullptr, "preview image object creation failed");
		auto* effect = object->addComponent<ParticleEffectComponent>();
		require(effect != nullptr, "preview image component creation failed");
		auto settings = makeSteps(1, 0).front().settings;
		settings.looping = true;
		settings.duration = 2.0f;
		object->getTransform()->setPosition(Vector3(0, 0, 0.5f));
		GameSession::instance().setParticlePreviewSelection(object->getGUID());
		require(effect->setSettings(settings) && effect->startPreview(), "preview image setup failed");
		std::vector<std::uint8_t> expected;
		for (int index = 0; index < 4; ++index)
		{
			effect->updatePreview(step);
			expected = test.draw();
		}
		require(std::any_of(expected.begin(), expected.end(), [](const auto value) { return value != 0; }),
			"GPU preview image was empty");
		require(effect->seekPreview(4 * step), "GPU preview image seek failed");
		effect->updatePreview(0.0f);
		require(test.draw() == expected, "GPU preview seek differs from fixed-step playback");
		settings.duration = 4 * step;
		settings.lifetimeMin = settings.lifetimeMax = 10.0f;
		settings.speedMin = settings.speedMax = 0.0f;
		require(effect->setSettings(settings) && effect->startPreview(), "prewarm image reference setup failed");
		effect->updatePreview(4 * step);
		const auto prewarmReference = test.draw();
		require(std::any_of(prewarmReference.begin(), prewarmReference.end(), [](const auto value) { return value != 0; }),
			"prewarm image reference was empty");
		settings.prewarm = true;
		settings.startDelay = 2 * step;
		require(effect->setSettings(settings) && effect->startPreview(), "prewarm image setup failed");
		effect->updatePreview(0.0f);
		const auto delayedImage = test.draw();
		require(std::none_of(delayedImage.begin(), delayedImage.end(), [](const auto value) { return value != 0; }),
			"prewarm delay was visible");
		effect->updatePreview(2 * step);
		require(test.draw() == prewarmReference, "prewarm delay changed the GPU preview image");
		settings.prewarm = false;
		settings.startDelay = 0.0f;
		settings.simulationSpeed = 4.0f;
		require(effect->setSettings(settings) && effect->setPreviewSpeed(4.0f) && effect->startPreview(),
			"high-speed GPU preview image setup failed");
		effect->updatePreview(0.25f);
		const auto fastImage = test.draw();
		require(std::any_of(fastImage.begin(), fastImage.end(), [](const auto value) { return value != 0; }),
			"high-speed GPU preview image was empty");
		effect->stopPreview();
		manager.clear();
		queue.clear();
	}
}

int main()
{
	LoggerConfig logger;
	logger.useFile = false;
	logger.useDebugOutput = false;
	require(Logger::instance().initialize(logger), "logger initialization failed");
	RenderTest test;
	test.initialize();
	auto& queue = ParticleRenderSubmissionQueue::instance();
	for (int scenario = 0; scenario < 7; ++scenario)
	{
		const auto batched = makeSteps(static_cast<std::uint64_t>(scenario * 2 + 1), scenario);
		for (const auto& step : batched)
			require(queue.submitGpuEmitter(step), "batched submission failed");
		const auto batchedImage = test.draw();
		const auto separate = makeSteps(static_cast<std::uint64_t>(scenario * 2 + 2), scenario);
		std::vector<std::uint8_t> separateImage;
		std::vector<std::uint8_t> initialImage;
		for (const auto& step : separate)
		{
			require(queue.submitGpuEmitter(step), "separate submission failed");
			separateImage = test.draw();
			if (initialImage.empty())
				initialImage = separateImage;
		}
		require(std::any_of(batchedImage.begin(), batchedImage.end(), [](const auto value) { return value != 0; }),
			"particle image was empty");
		require(initialImage != separateImage, "later updates did not change the particle image");
		require(batchedImage == separateImage, "batched GPU output differs from separate updates");
	}
	for (const int scenario : { 0, 3 })
	{
		auto reference = makeSteps(100 + scenario, scenario);
		for (const auto& step : reference)
			require(queue.submitGpuEmitter(step), "reference submission failed");
		const auto referenceImage = test.draw();
		auto hidden = makeSteps(200 + scenario, scenario);
		for (auto& step : hidden)
		{
			step.visible = false;
			require(queue.submitGpuEmitter(step), "hidden submission failed");
			const auto hiddenImage = test.draw();
			require(std::none_of(hiddenImage.begin(), hiddenImage.end(), [](const auto value) { return value != 0; }),
				"hidden emitter was drawn");
		}
		auto reveal = hidden.back();
		reveal.visible = true;
		reveal.clear = false;
		reveal.deltaTime = 0.0f;
		reveal.emission = {};
		require(queue.submitGpuEmitter(reveal), "reveal submission failed");
		require(test.draw() == referenceImage, "hidden updates did not match visible GPU simulation");

		auto mixedHidden = makeSteps(300 + scenario, scenario);
		auto mixedVisible = makeSteps(400 + scenario, scenario);
		for (auto& step : mixedHidden)
		{
			step.visible = false;
			require(queue.submitGpuEmitter(step), "mixed hidden submission failed");
		}
		for (const auto& step : mixedVisible)
			require(queue.submitGpuEmitter(step), "mixed visible submission failed");
		require(test.draw() == referenceImage, "hidden emitter affected visible rendering");
	}
	testRibbonRendering(test);
	testGpuMeshRendering(test);
	testGpuOnlyPlayback();
	testPrewarm();
	testPausedStep();
	testGpuPreview();
	testGpuPreviewImage(test);
	test.finalize();
	Logger::instance().finalize();
	std::cout << "Particle GPU rendering tests passed.\n";
}
