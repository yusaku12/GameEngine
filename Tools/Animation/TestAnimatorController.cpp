#include <cmath>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>
#include "Assets\Animation\Serialization\AnimatorControllerSerializer.h"

int main(int argc, char** argv)
{
	if (argc != 2)
		return 1;
	const std::filesystem::path path(argv[1]);
	Engine::AnimatorControllerAsset source;
	source.guid = { 1, 2 };
	source.name = "Controller";
	source.skeletonGuid = { 3, 4 };
	source.skeletonSignature = { 5, 6 };
	source.layerId = 1;
	source.layerName = "Base";
	source.defaultState = 1;
	Engine::AnimatorState state;
	state.id = 1;
	state.name = "Idle";
	state.clipGuid = { 7, 8 };
	state.editorX = 0.0f;
	state.editorY = -100.0f;
	source.states.push_back(state);
	Engine::AnimatorState next = state;
	next.id = 2;
	next.name = "Run";
	next.editorX = 230.0f;
	next.editorY = 120.0f;
	source.states.push_back(next);
	source.parameters.push_back({ 1, "Speed", Engine::AnimatorParameterType::Float });
	Engine::AnimatorTransition transition;
	transition.id = 1;
	transition.sourceState = 1;
	transition.destinationState = 2;
	transition.duration = 0.25f;
	transition.hasExitTime = true;
	transition.exitTime = 0.8f;
	transition.conditions.push_back({ 1, Engine::AnimatorConditionMode::Greater, 2.0f });
	source.transitions.push_back(transition);
	Engine::Serialization::AnimatorControllerSerializer serializer;
	Engine::AnimatorControllerAsset loaded;
	if (!serializer.save(path, source) || !serializer.load(path, loaded)
		|| loaded.states.size() != 2 || loaded.states[0].editorX != 0.0f
		|| loaded.states[0].editorY != -100.0f || loaded.states[1].clipGuid != state.clipGuid
		|| loaded.states[1].editorX != 230.0f || loaded.states[1].editorY != 120.0f
		|| loaded.parameters.size() != 1 || loaded.transitions.size() != 1
		|| loaded.transitions[0].conditions.size() != 1
		|| loaded.transitions[0].conditions[0].floatThreshold != 2.0f
		|| loaded.transitions[0].destinationState != 2)
		return 2;
	source.states[0].editorX.reset();
	source.states[0].editorY.reset();
	if (!serializer.save(path, source) || !serializer.load(path, loaded)
		|| loaded.states[0].editorX || loaded.states[0].editorY)
		return 3;
	source.states[0].editorX = 1.0f;
	if (serializer.save(path, source))
		return 4;
	source.states[0].editorY = std::numeric_limits<float>::infinity();
	if (serializer.save(path, source))
		return 5;
	if (!serializer.load(path, loaded) || loaded.states[0].editorX || loaded.states[0].editorY
		|| loaded.transitions[0].conditions[0].floatThreshold != 2.0f)
		return 6;
	std::error_code error;
	std::filesystem::remove(path, error);
	return error ? 7 : 0;
}
