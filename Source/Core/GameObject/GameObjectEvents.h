#pragma once

#include "Core\GameObject\GameObjectReference.h"
#include "Core\Logging\Logger.h"
#include <algorithm>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <typeindex>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Engine
{
	namespace Detail
	{
		struct GameObjectEventSlot
		{
			virtual ~GameObjectEventSlot() = default;
			bool active = true;
		};

		template <typename Event>
		struct TypedGameObjectEventSlot final : GameObjectEventSlot
		{
			explicit TypedGameObjectEventSlot(std::function<void(const Event&)> handler)
				: callback(std::move(handler)) {}
			std::function<void(const Event&)> callback;
		};

		struct GameObjectEventState
		{
			std::unordered_map<std::type_index, std::vector<std::shared_ptr<GameObjectEventSlot>>> slots;
		};
	}

	/**
	 * @brief GameObjectイベントの購読を所有する移動専用ハンドル。
	 * @details 破棄またはdisconnect時に購読を解除する。
	 * @thread_safety 対象のGameObjectと同様に外部で直列化すること。
	 */
	class GameObjectEventConnection
	{
	public:
		GameObjectEventConnection() = default;
		~GameObjectEventConnection() { disconnect(); }
		GameObjectEventConnection(const GameObjectEventConnection&) = delete;
		GameObjectEventConnection& operator=(const GameObjectEventConnection&) = delete;
		GameObjectEventConnection(GameObjectEventConnection&& other) noexcept
			: m_slot(std::move(other.m_slot)), m_state(std::move(other.m_state)),
			  m_type(other.m_type), m_owner(std::move(other.m_owner)) {}
		GameObjectEventConnection& operator=(GameObjectEventConnection&& other) noexcept
		{
			if (this != &other)
			{
				disconnect();
				m_slot = std::move(other.m_slot);
				m_state = std::move(other.m_state);
				m_type = other.m_type;
				m_owner = std::move(other.m_owner);
			}
			return *this;
		}

		/** @brief 購読を解除する。複数回呼び出しても安全。 */
		void disconnect() noexcept
		{
			const auto slot = m_slot.lock();
			if (slot)
				slot->active = false;
			if (const auto state = m_state.lock())
			{
				const auto found = state->slots.find(m_type);
				if (found != state->slots.end())
				{
					std::erase_if(found->second, [&slot](const auto& entry) { return entry == slot; });
					if (found->second.empty())
						state->slots.erase(found);
				}
			}
			m_slot.reset();
			m_state.reset();
		}

		/** @brief 発行元と購読の両方が有効な場合にtrueを返す。 */
		bool isConnected() const noexcept
		{
			const auto slot = m_slot.lock();
			return slot && slot->active && m_owner.get() != nullptr;
		}

	private:
		friend class GameObjectEvents;
		GameObjectEventConnection(const std::shared_ptr<Detail::GameObjectEventSlot>& slot,
			const std::shared_ptr<Detail::GameObjectEventState>& state, const std::type_index type,
			const GameObjectReference& owner) noexcept : m_slot(slot), m_state(state), m_type(type), m_owner(owner) {}
		std::weak_ptr<Detail::GameObjectEventSlot> m_slot;
		std::weak_ptr<Detail::GameObjectEventState> m_state;
		std::type_index m_type = typeid(void);
		GameObjectReference m_owner;
	};

	/**
	 * @brief 1つのGameObjectに限定された型付き同期イベント。
	 * @details 購読は実行時のみでScene、Prefab、Play複製には保存されない。
	 * @thread_safety 対象のGameObjectと同様に外部で直列化すること。
	 */
	class GameObjectEvents
	{
	public:
		GameObjectEvents(const GameObjectEvents&) = delete;
		GameObjectEvents& operator=(const GameObjectEvents&) = delete;
		GameObjectEvents(GameObjectEvents&&) = delete;
		GameObjectEvents& operator=(GameObjectEvents&&) = delete;

		/**
		 * @brief イベント型に対するハンドラーを登録する。
		 * @details 戻り値のハンドルを保持している間のみ購読が有効。
		 * @tparam Event 購読するイベント型。
		 * @param handler const Event&を受け取る関数。
		 * @return 購読ハンドル。失敗時は無効なハンドル。
		 */
		template <typename Event, typename Handler>
		GameObjectEventConnection subscribe(Handler&& handler)
		{
			static_assert(std::is_same_v<Event, std::remove_cvref_t<Event>>);
			const GameObjectReference owner = m_owner;
			if (owner.get() == nullptr)
			{
				LOG_ERROR("[GameObjectEvents] Cannot subscribe to a destroyed GameObject.");
				return {};
			}
			try
			{
				std::function<void(const Event&)> callback(std::forward<Handler>(handler));
				if (!callback)
				{
					LOG_ERROR("[GameObjectEvents] Cannot register an empty handler.");
					return {};
				}
				if (owner.get() == nullptr)
				{
					LOG_ERROR("[GameObjectEvents] The GameObject was destroyed while creating an event handler.");
					return {};
				}
				auto state = m_state ? m_state : std::make_shared<Detail::GameObjectEventState>();
				auto slot = std::make_shared<Detail::TypedGameObjectEventSlot<Event>>(std::move(callback));
				const std::type_index type(typeid(Event));
				auto& slots = state->slots[type];
				slots.push_back(slot);
				if (owner.get() == nullptr)
				{
					LOG_ERROR("[GameObjectEvents] The GameObject was destroyed while registering an event handler.");
					return {};
				}
				m_state = state;
				return GameObjectEventConnection(slot, state, type, owner);
			}
			catch (const std::bad_alloc&)
			{
				LOG_ERROR("[GameObjectEvents] Failed to allocate an event subscription.");
			}
			catch (const std::length_error&)
			{
				LOG_ERROR("[GameObjectEvents] Event subscription capacity exceeded.");
			}
			catch (const std::exception& exception)
			{
				LOG_ERROR("[GameObjectEvents] Failed to create an event handler: {}", exception.what());
			}
			catch (...)
			{
				LOG_ERROR("[GameObjectEvents] Failed to create an event handler due to an unknown exception.");
			}
			return {};
		}

		/**
		 * @brief 同じ型のイベントを購読中のハンドラーへ同期的に通知する。
		 * @details 開始時の購読を登録順に呼び、途中の解除は即時反映する。
		 * 通知中の新しい購読は現在の通知には含まれない。入れ子の通知は可能。
		 * 発行元が破棄待ちになるか破棄された場合は残りの通知を中止する。
		 * @tparam Event コピー可能なイベント型。
		 * @param event 通知内容。呼び出し中はコピーを使用する。
		 * @return ハンドラーの失敗や発行元の破棄がなければtrue。
		 */
		template <typename Event>
		bool publish(const Event& event)
		{
			static_assert(std::is_same_v<Event, std::remove_cvref_t<Event>>);
			static_assert(std::is_copy_constructible_v<Event>);
			const GameObjectReference owner = m_owner;
			const auto state = m_state;
			if (owner.get() == nullptr)
			{
				LOG_ERROR("[GameObjectEvents] Cannot publish from a destroyed GameObject.");
				return false;
			}
			if (!state)
				return true;
			const auto found = state->slots.find(std::type_index(typeid(Event)));
			if (found == state->slots.end())
				return true;
			try
			{
				const auto slots = found->second;
				const Event payload(event);
				bool success = true;
				for (const auto& slot : slots)
				{
					if (owner.get() == nullptr)
						return false;
					if (!slot->active)
						continue;
					try
					{
						static_cast<Detail::TypedGameObjectEventSlot<Event>&>(*slot).callback(payload);
					}
					catch (const std::exception& exception)
					{
						LOG_ERROR("[GameObjectEvents] Event handler failed: {}", exception.what());
						success = false;
					}
					catch (...)
					{
						LOG_ERROR("[GameObjectEvents] Event handler failed with an unknown exception.");
						success = false;
					}
				}
				return owner.get() != nullptr && success;
			}
			catch (const std::exception& exception)
			{
				LOG_ERROR("[GameObjectEvents] Failed to prepare event notification: {}", exception.what());
			}
			catch (...)
			{
				LOG_ERROR("[GameObjectEvents] Failed to prepare event notification due to an unknown exception.");
			}
			return false;
		}

	private:
		friend class GameObject;
		explicit GameObjectEvents(GameObject& owner) { m_owner.set(&owner); }
		GameObjectReference m_owner;
		std::shared_ptr<Detail::GameObjectEventState> m_state;
	};
}
