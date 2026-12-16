#include "Pch.h"
#include "Core\GameObject\GameObjectReference.h"
#include "Core\GameObject\GameObject.h"
#include "Core\Logging\Logger.h"

namespace Engine
{
	bool GameObjectReference::set(GameObject* const object) noexcept
	{
		if (object == nullptr)
		{
			setGUID({});
			return true;
		}
		if (!object->m_referenceLifetime)
		{
			LOG_ERROR("[GameObjectReference] Cannot reference a GameObject during destruction.");
			return false;
		}
		for (const GameObject* current = object; current != nullptr; current = current->getParent())
		{
			if (current->isDestroyRequested())
			{
				LOG_ERROR("[GameObjectReference] Cannot reference an object awaiting destruction.");
				return false;
			}
		}
		m_guid = object->getGUID();
		m_lifetime = object->m_referenceLifetime;
		return true;
	}

	void GameObjectReference::setGUID(const ObjectGUID guid) noexcept
	{
		m_guid = guid;
		m_lifetime.reset();
	}

	bool GameObjectReference::resolve(const ObjectReferenceMap& objects) noexcept
	{
		m_lifetime.reset();
		if (!m_guid.isValid())
			return true;
		const auto found = objects.find(m_guid);
		if (found == objects.end() || found->second == nullptr)
		{
			LOG_ERROR("[GameObjectReference] Could not resolve GameObject GUID {:016x}{:016x}.",
				m_guid.high, m_guid.low);
			return false;
		}
		return set(found->second);
	}

	GameObject* GameObjectReference::get() const noexcept
	{
		const auto lifetime = m_lifetime.lock();
		if (!lifetime)
			return nullptr;
		for (const GameObject* current = lifetime->object; current != nullptr; current = current->getParent())
		{
			if (current->isDestroyRequested())
				return nullptr;
		}
		return lifetime->object;
	}
}
