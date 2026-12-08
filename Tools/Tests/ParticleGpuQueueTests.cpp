#include "Pch.h"
#include "Graphics\Effects\ParticleRenderSubmission.h"
#include <iostream>
#include <thread>

namespace
{
	using namespace Engine;

	void require(const bool condition, const char* message)
	{
		if (!condition)
		{
			std::cerr << message << '\n';
			std::abort();
		}
	}

	ParticleGpuEmitterSubmission makeUpdate(const std::uint64_t id, const std::uint32_t seed)
	{
		ParticleGpuEmitterSubmission update;
		update.id = id;
		update.deltaTime = 0.1f;
		update.spawnSeed = seed;
		return update;
	}

	std::vector<ParticleGpuEmitterBatch> consume(ParticleRenderSubmissionQueue& queue,
		std::vector<std::uint64_t>& removed)
	{
		std::vector<ParticleRenderRibbon> ribbons;
		std::vector<ParticleGpuEmitterBatch> batches;
		queue.consume(ribbons, batches, removed);
		return batches;
	}
}

int main()
{
	auto& queue = ParticleRenderSubmissionQueue::instance();
	queue.clear();
	ParticleRenderRibbon ribbon;
	ribbon.points = {
		{ Vector3(0, 0, 0), Vector4::One, 0.1f },
		{ Vector3(1, 0, 0), Vector4::One, 0.1f },
	};
	require(queue.submitRibbons(std::span(&ribbon, 1)), "ribbon submission failed");
	ribbon.points.back().width = 0.0f;
	require(!queue.submitRibbons(std::span(&ribbon, 1)), "invalid ribbon was accepted");
	require(queue.submitGpuEmitter(makeUpdate(42, 42)), "mixed GPU submission failed");
	std::vector<ParticleRenderRibbon> submittedRibbons;
	std::vector<ParticleGpuEmitterBatch> mixedBatches;
	std::vector<std::uint64_t> mixedRemoved;
	queue.consume(submittedRibbons, mixedBatches, mixedRemoved);
	require(submittedRibbons.size() == 1 && submittedRibbons.front().points.back().width == 0.1f
		&& mixedBatches.size() == 1 && mixedBatches.front().updates.front().id == 42 && mixedRemoved.empty(),
		"ribbon and GPU submissions were not retained independently");
	auto first = makeUpdate(1, 10);
	first.clear = true;
	require(queue.submitGpuEmitter(first), "first update failed");
	require(queue.submitGpuEmitter(makeUpdate(2, 20)), "second emitter failed");
	auto next = makeUpdate(1, 11);
	next.motion.resetDistance = true;
	require(queue.submitGpuEmitter(next), "second update failed");
	require(queue.submitGpuEmitter(makeUpdate(1, 12)), "third update failed");
	std::vector<std::uint64_t> removed;
	auto batches = consume(queue, removed);
	require(batches.size() == 2 && batches[0].updates.size() == 3 && batches[1].updates.size() == 1,
		"updates were not grouped by emitter");
	require(batches[0].updates[0].spawnSeed == 10 && batches[0].updates[0].clear
		&& batches[0].updates[1].spawnSeed == 11 && batches[0].updates[1].motion.resetDistance
		&& batches[0].updates[2].spawnSeed == 12 && !batches[0].updates[2].clear,
		"update order or flags changed");

	require(queue.submitGpuEmitter(makeUpdate(1, 30)), "update before removal failed");
	queue.removeGpuEmitter(1);
	require(queue.submitGpuEmitter(makeUpdate(1, 31)), "update after removal failed");
	batches = consume(queue, removed);
	require(removed.empty() && batches.size() == 1 && batches[0].updates.size() == 1
		&& batches[0].updates[0].spawnSeed == 31 && batches[0].updates[0].clear,
		"removal followed by reuse did not reset the emitter");
	queue.removeGpuEmitter(1);
	batches = consume(queue, removed);
	require(batches.empty() && removed.size() == 1 && removed[0] == 1, "removal was not delivered");

	queue.clear();
	auto submitThread = [&queue](const std::uint64_t id)
		{
			for (std::uint32_t seed = 0; seed < 32; ++seed)
				require(queue.submitGpuEmitter(makeUpdate(id, seed)), "concurrent submission failed");
		};
	std::thread a(submitThread, 3);
	std::thread b(submitThread, 4);
	a.join();
	b.join();
	batches = consume(queue, removed);
	require(batches.size() == 2, "concurrent emitters were not retained");
	for (const auto& batch : batches)
	{
		require(batch.updates.size() == 32, "concurrent updates were lost");
		for (std::uint32_t index = 0; index < 32; ++index)
			require(batch.updates[index].spawnSeed == index, "concurrent update order changed");
	}

	queue.clear();
	for (std::uint64_t id = 1; id <= 16; ++id)
	{
		auto update = makeUpdate(id, 1);
		update.settings.maxParticles = 4096;
		require(queue.submitGpuEmitter(update), "GPU particle capacity filled early");
	}
	require(!queue.submitGpuEmitter(makeUpdate(17, 1)), "GPU particle capacity was exceeded");
	auto smaller = makeUpdate(1, 2);
	smaller.settings.maxParticles = 1;
	require(queue.submitGpuEmitter(smaller), "existing emitter update was rejected");
	require(!queue.submitGpuEmitter(makeUpdate(17, 1)), "earlier GPU capacity was not reserved");
	queue.removeGpuEmitter(1);
	require(queue.submitGpuEmitter(makeUpdate(17, 1)), "removal did not release GPU particle capacity");
	queue.clear();
	for (std::size_t index = 0; index < ParticleRenderSubmissionQueue::MAX_PENDING_GPU_UPDATES; ++index)
		require(queue.submitGpuEmitter(makeUpdate(5, static_cast<std::uint32_t>(index))), "queue filled early");
	require(!queue.submitGpuEmitter(makeUpdate(5, 0)), "queue accepted an update beyond its limit");
	queue.removeGpuEmitter(5);
	require(queue.submitGpuEmitter(makeUpdate(5, 0)), "removal did not release queue capacity");
	batches = consume(queue, removed);
	require(batches.size() == 1 && batches[0].updates.size() == 1 && batches[0].updates[0].clear,
		"queue contents changed after its limit was reached");
	queue.clear();
	std::cout << "Particle GPU queue tests passed.\n";
}
