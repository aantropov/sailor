#pragma once
#include "Containers/Containers.h"
#include "Containers/Concepts.h"
#include "Core/Defines.h"
#include "Core/IReflectable.h"
#include <refl.hpp>
#include "Engine/Object.h"
#include "Engine/Types.h"
#include "Memory/ObjectPtr.hpp"
#include "RHI/Types.h"
#include "YamlSerializable.h"
#include <limits>
#include <string_view>
#include <vector>

using refl::reflect;
using refl::descriptor::type_descriptor;

namespace Sailor::RHI
{
	enum class EShadowType : uint32_t;
}

#define SAILOR_REFLECTION_AUTO_REGISTRATION(__CLASSNAME__) \
	protected: \
	class SAILOR_API RegistrationFactoryMethod \
	{ \
	public: \
		RegistrationFactoryMethod(const ::Sailor::TypeInfo& type) \
		{ \
			if (!s_bRegistered) \
			{ \
				::Sailor::Reflection::RegisterType(type.Name(), &type); \
				if constexpr (::Sailor::IsDefaultConstructible<__CLASSNAME__> && ::Sailor::IsBaseOf<::Sailor::Object, __CLASSNAME__>) \
				{ \
					auto placementNew = [](void* ptr) mutable \
					{ \
						return new (ptr) __CLASSNAME__(); \
					}; \
					::Sailor::Reflection::RegisterFactoryMethod(type, placementNew); \
					::Sailor::Reflection::RegisterCDO<__CLASSNAME__>(type); \
				} \
				s_bRegistered = true; \
			} \
		} \
	protected: \
		static inline bool s_bRegistered = false; \
	}; \
	static inline volatile RegistrationFactoryMethod s_registrationFactoryMethod{ GetStaticTypeInfo() };
#define SAILOR_REFLECTABLE(__CLASSNAME__) \
	public: \
	static const ::Sailor::TypeInfo& GetStaticTypeInfo() \
	{ \
		return ::Sailor::TypeInfo::Get<__CLASSNAME__>(); \
	} \
	virtual const ::Sailor::TypeInfo& GetTypeInfo() const override \
	{ \
		return ::Sailor::TypeInfo::Get<::refl::trait::remove_qualifiers_t<decltype(*this)>>(); \
	} \
	virtual ::Sailor::ReflectedData GetReflectedData() const override \
	{ \
		return ::Sailor::Reflection::ReflectStatic<::refl::trait::remove_qualifiers_t<decltype(*this)>>(this); \
	} \
	virtual void ApplyReflection(const ::Sailor::ReflectedData& reflection) override \
	{ \
		__CLASSNAME__::ApplyReflection_Impl<__CLASSNAME__>(this, reflection); \
	} \
	virtual bool ResolveRefs(const ::Sailor::ReflectedData& reflection, const ::Sailor::TMap<::Sailor::InstanceId, ::Sailor::ObjectPtr>& resolveContext, bool bImmediate = true) override \
	{ \
		return __CLASSNAME__::ResolveRefs_Impl<__CLASSNAME__>(this, reflection, resolveContext, bImmediate); \
	} \
	SAILOR_REFLECTION_AUTO_REGISTRATION(__CLASSNAME__) \
	private: \
	template<typename T> \
	friend struct ::refl_impl::metadata::type_info__; \

#if defined(SAILOR_WORKSPACE_MODULE)
#define SAILOR_WORKSPACE_REFLECTABLE(__CLASSNAME__) \
	public: \
	static const ::Sailor::TypeInfo& GetStaticTypeInfo() \
	{ \
		return ::Sailor::TypeInfo::Get<__CLASSNAME__>(); \
	} \
	virtual const ::Sailor::TypeInfo& GetTypeInfo() const override \
	{ \
		return ::Sailor::TypeInfo::Get<::refl::trait::remove_qualifiers_t<decltype(*this)>>(); \
	} \
	virtual ::Sailor::ReflectedData GetReflectedData() const override \
	{ \
		return ::Sailor::Reflection::ReflectStatic<::refl::trait::remove_qualifiers_t<decltype(*this)>>(this); \
	} \
	virtual void ApplyReflection(const ::Sailor::ReflectedData& reflection) override \
	{ \
		__CLASSNAME__::ApplyReflection_Impl<__CLASSNAME__>(this, reflection); \
	} \
	virtual bool ResolveRefs(const ::Sailor::ReflectedData& reflection, const ::Sailor::TMap<::Sailor::InstanceId, ::Sailor::ObjectPtr>& resolveContext, bool bImmediate = true) override \
	{ \
		return __CLASSNAME__::ResolveRefs_Impl<__CLASSNAME__>(this, reflection, resolveContext, bImmediate); \
	} \
	private: \
	template<typename T> \
	friend struct ::refl_impl::metadata::type_info__; \

#endif

namespace Sailor
{
	struct ReflectedTypeCatalog;
	struct WorldDependencies;
	namespace Workspace
	{
		class WorkspaceModuleManager;
	}

	namespace Attributes
	{
		template<typename... TExtensions>
		struct Asset;

		struct Transient : refl::attr::usage::field, refl::attr::usage::function { };
		struct SkipCDO : refl::attr::usage::field, refl::attr::usage::function { };

		struct Range : refl::attr::usage::member
		{
			constexpr Range(double min, double max) noexcept
				: m_min(min)
				, m_max(max)
			{
			}

			double m_min;
			double m_max;
		};
	}

	namespace Internal
	{
		template<typename T> struct TReflectedVector : std::false_type {};
		template<typename T, typename TAllocator>
		struct TReflectedVector<TVector<T, TAllocator>> : std::true_type { using ElementType = T; };
	}

#if defined(_MSC_VER)
# pragma warning(push)
# pragma warning(disable: 4251)
#endif

	class SAILOR_SHARED_API TypeInfo : public IYamlSerializable
	{
	public:

		struct PropertyRange
		{
			double m_min = 0.0;
			double m_max = 0.0;
		};

		virtual YAML::Node Serialize() const;
		virtual void Deserialize(const YAML::Node& inData);
		YAML::Node SerializeAssetType() const;
		void AppendValueTypes(YAML::Node& catalog, TSet<std::string>& types, TSet<std::string>& enums) const;
		const YAML::Node* GetDefaultValues() const;
		void CollectDependencies(const YAML::Node& properties, WorldDependencies& out) const;
		bool HasAmbiguousProperties() const { return m_bHasAmbiguousProperties; }

		// instances can be obtained only through calls to Get()
		template <typename T>
		static SAILOR_MODULE_LOCAL const TypeInfo& Get()
		{
			static const TypeInfo ti(refl::reflect<T>());
			return ti;
		}

		const std::string& Name() const { return m_name; }
		const std::string& Base() const { return m_base; }
		const TMap<std::string, std::string>& Properties() const { return m_props; }
		const TMap<std::string, PropertyRange>& PropertyRanges() const { return m_propertyRanges; }

		size_t Size() const { return m_size; }
		size_t Alignment() const { return m_alignment; }
		size_t GetHash() const { std::hash<std::string> h; return h(m_name); }

		// TODO: Should we optimize that?
		bool operator==(const TypeInfo& rhs) const { return m_name == rhs.Name(); }

		template<typename TEnum>
		static std::string GetReflectedEnumTypeName()
		{
			using EnumType = ::refl::trait::remove_qualifiers_t<TEnum>;
			return "enum " + GetCanonicalCppTypeName<EnumType>();
		}

		template<typename TProperty>
		static std::string GetReflectedPropertyTypeName()
		{
			using PropertyType = ::refl::trait::remove_qualifiers_t<TProperty>;

			if constexpr (std::is_same_v<PropertyType, FileId>)
			{
				return "FileId";
			}
			else if constexpr (std::is_same_v<PropertyType, InstanceId>)
			{
				return "InstanceId";
			}
			else if constexpr (std::is_same_v<PropertyType, std::string>)
			{
				return "string";
			}
			else if constexpr (std::is_same_v<PropertyType, bool>)
			{
				return "bool";
			}
			else if constexpr (std::is_same_v<PropertyType, float>)
			{
				return "float";
			}
			else if constexpr (std::is_same_v<PropertyType, int32_t>)
			{
				return "int32";
			}
			else if constexpr (std::is_same_v<PropertyType, uint32_t>)
			{
				return "uint32";
			}
			else if constexpr (Internal::TReflectedVector<PropertyType>::value)
			{
				return "List<" + GetReflectedPropertyTypeName<typename Internal::TReflectedVector<PropertyType>::ElementType>() + ">";
			}
			else if constexpr (std::is_enum_v<PropertyType>)
			{
				return GetReflectedEnumTypeName<PropertyType>();
			}
			else if constexpr (IsObjectPtr<PropertyType>)
			{
				using ElementType = std::remove_cv_t<TemplateParameter_t<PropertyType>>;
				return "TObjectPtr<" + GetCanonicalCppTypeName<ElementType>() + ">";
			}
			else if constexpr (refl::trait::is_reflectable_v<PropertyType>)
			{
				return refl::reflect<PropertyType>().name.c_str();
			}
			else
			{
				return typeid(PropertyType).name();
			}
		}

	private:
		template<typename T>
		static std::string GetCanonicalCppTypeName()
		{
#if defined(__clang__) || defined(__GNUC__)
			const std::string_view signature = __PRETTY_FUNCTION__;
			constexpr std::string_view marker = "T = ";
			const size_t begin = signature.find(marker);
			const size_t end = signature.find_first_of(";]", begin + marker.size());
			if (begin == std::string_view::npos || end == std::string_view::npos)
			{
				return {};
			}
			std::string_view typeName = signature.substr(begin + marker.size(), end - begin - marker.size());
#elif defined(_MSC_VER)
			const std::string_view signature = __FUNCSIG__;
			constexpr std::string_view marker = "GetCanonicalCppTypeName<";
			const size_t begin = signature.find(marker);
			const size_t end = signature.rfind(">(void)");
			if (begin == std::string_view::npos || end == std::string_view::npos)
			{
				return {};
			}
			std::string_view typeName = signature.substr(begin + marker.size(), end - begin - marker.size());
#else
#error Unsupported compiler for stable reflected C++ type names
#endif

			constexpr std::string_view prefixes[] = { "class ", "struct ", "enum " };
			for (const std::string_view prefix : prefixes)
			{
				if (typeName.starts_with(prefix))
				{
					typeName.remove_prefix(prefix.size());
					break;
				}
			}

			return std::string(typeName);
		}

		using DependencyReader = void (*)(const YAML::Node&, WorldDependencies&);
		DependencyReader m_collectDependencies = nullptr;
		TMap<std::string, DependencyReader> m_assetProperties;

		static void CollectReference(const YAML::Node& value, WorldDependencies& out);

		template<typename T>
		static constexpr DependencyReader DependencyReaderFor()
		{
			if constexpr (std::is_same_v<T, FileId> || IsObjectPtr<T>)
			{
				return &CollectReference;
			}
			else if constexpr (Internal::TReflectedVector<T>::value)
			{
				using Element = typename Internal::TReflectedVector<T>::ElementType;
				if constexpr (DependencyReaderFor<Element>() != nullptr)
				{
					return [](const YAML::Node& values, WorldDependencies& out)
					{
						for (const auto& value : values)
						{
							DependencyReaderFor<Element>()(value, out);
						}
					};
				}
			}
			else if constexpr (refl::trait::is_reflectable_v<T> && !std::is_same_v<T, InstanceId> && !IsBaseOf<IReflectable, T>)
			{
				return [](const YAML::Node& value, WorldDependencies& out)
				{
					Get<T>().CollectDependencies(value, out);
				};
			}
			return nullptr;
		}

		std::string m_name;
		std::string m_base;
		size_t m_size;
		size_t m_alignment;
		bool m_bHasAmbiguousProperties = false;
		TMap<std::string, std::string> m_props;
		TMap<std::string, PropertyRange> m_propertyRanges;
		TVector<std::string> m_readOnlyProperties;
		YAML::Node (*m_serializeAssetType)() = nullptr;
		void (*m_appendValueTypes)(YAML::Node&, TSet<std::string>&, TSet<std::string>&) = nullptr;
		const YAML::Node* (*m_getDefaultValues)() = nullptr;

		template<typename T>
		static SAILOR_MODULE_LOCAL const YAML::Node* CaptureDefaultValues();

		struct PropertyDeclaration
		{
			std::string_view m_declarator;
			std::string m_typeName;
			bool m_bIsReadable = false;
			bool m_bIsWritable = false;
		};

		template<typename TType>
		static bool HasAmbiguousPropertyDeclarations()
		{
			TMap<std::string_view, PropertyDeclaration> declarations;
			bool bAmbiguous = false;
			for_each(refl::reflect<TType>().members, [&](auto member)
				{
					constexpr bool bWritable = is_writable(member);
					constexpr bool bReadable = is_readable(member) &&
						!refl::descriptor::has_attribute<Attributes::Transient>(member) &&
						!refl::descriptor::has_attribute<Attributes::SkipCDO>(member);
					if constexpr (bWritable || bReadable)
					{
						const auto reader = get_reader(member);
						using PropertyType = refl::trait::remove_qualifiers_t<decltype(reader(std::declval<TType&>()))>;
						const std::string_view name = [&]() -> std::string_view
						{
							if constexpr (is_field(member) && !IsBaseOf<IReflectable, TType>) return GetYamlFieldName(member);
							else return get_display_name(member);
						}();
						PropertyDeclaration declaration{
							refl::descriptor::get_declarator(member).name.c_str(),
							GetReflectedPropertyTypeName<PropertyType>(), bReadable, bWritable };
						auto existing = declarations.Find(name);
						if (existing == declarations.end())
						{
							declarations.Insert(name, std::move(declaration));
						}
						else
						{
							auto& previous = existing.Value();
							bAmbiguous |= previous.m_declarator != declaration.m_declarator ||
								previous.m_typeName != declaration.m_typeName ||
								(previous.m_bIsReadable && bReadable) || (previous.m_bIsWritable && bWritable);
							previous.m_bIsReadable |= bReadable;
							previous.m_bIsWritable |= bWritable;
						}
					}
				});
			return bAmbiguous;
		}

		template<typename T>
		static SAILOR_MODULE_LOCAL void AppendValueType(YAML::Node& catalog, TSet<std::string>& types, TSet<std::string>& enums)
		{
			if constexpr (Internal::TReflectedVector<T>::value)
			{
				AppendValueType<typename Internal::TReflectedVector<T>::ElementType>(catalog, types, enums);
			}
			else if constexpr (std::is_enum_v<T>)
			{
				const auto name = GetReflectedEnumTypeName<T>();
				if (!enums.Insert(name)) return;
				YAML::Node values(YAML::NodeType::Sequence);
				for (const auto value : magic_enum::enum_names<T>()) values.push_back(value);
				YAML::Node entry;
				entry[name] = values;
				catalog["enums"].push_back(entry);
			}
			else if constexpr (std::is_class_v<T> && refl::trait::is_reflectable_v<T> && !IsBaseOf<IReflectable, T> &&
				!std::is_same_v<T, FileId> && !std::is_same_v<T, InstanceId>)
			{
				const auto& type = Get<T>();
				if (!types.Insert(type.Name())) return;
				catalog["engineTypes"].push_back(type.Serialize());
				YAML::Node defaults;
				defaults["typename"] = type.Name();
				static const YAML::Node defaultValues = Sailor::SerializeReflected(T{});
				defaults["defaultValues"] = YAML::Clone(defaultValues);
				catalog["cdos"].push_back(defaults);
				type.m_appendValueTypes(catalog, types, enums);
			}
		}

		template<typename TProperty, typename TMember>
		void AddPropertyRange(const std::string& propertyName, TMember)
		{
			if constexpr (refl::descriptor::has_attribute<Attributes::Range>(TMember{}))
			{
				static_assert(
					std::is_same_v<TProperty, float> ||
					std::is_same_v<TProperty, int32_t> ||
					std::is_same_v<TProperty, uint32_t>,
					"Attributes::Range supports only float, int32_t, and uint32_t properties");

				constexpr const auto& range =
					refl::descriptor::get_attribute<Attributes::Range>(TMember{});
				static_assert(
					range.m_min >= std::numeric_limits<double>::lowest() &&
					range.m_min <= std::numeric_limits<double>::max() &&
					range.m_max >= std::numeric_limits<double>::lowest() &&
					range.m_max <= std::numeric_limits<double>::max() &&
					range.m_min < range.m_max,
					"Attributes::Range bounds must be finite and min must be less than max");

				if constexpr (std::is_same_v<TProperty, float>)
				{
					static_assert(
						range.m_min >= std::numeric_limits<float>::lowest() &&
						range.m_max <= std::numeric_limits<float>::max(),
						"Attributes::Range bounds must be representable by float");
				}
				else if constexpr (std::is_same_v<TProperty, int32_t>)
				{
					static_assert(
						range.m_min >= static_cast<double>(std::numeric_limits<int32_t>::lowest()) &&
						range.m_max <= static_cast<double>(std::numeric_limits<int32_t>::max()) &&
						range.m_min == static_cast<double>(static_cast<int32_t>(range.m_min)) &&
						range.m_max == static_cast<double>(static_cast<int32_t>(range.m_max)),
						"Attributes::Range bounds must be representable integral int32_t values");
				}
				else if constexpr (std::is_same_v<TProperty, uint32_t>)
				{
					static_assert(
						range.m_min >= 0.0 &&
						range.m_max <= static_cast<double>(std::numeric_limits<uint32_t>::max()) &&
						range.m_min == static_cast<double>(static_cast<uint32_t>(range.m_min)) &&
						range.m_max == static_cast<double>(static_cast<uint32_t>(range.m_max)),
						"Attributes::Range bounds must be representable integral uint32_t values");
				}

				m_propertyRanges[propertyName] = PropertyRange{ range.m_min, range.m_max };
			}
		}

		template <typename T, typename... Fields>
		TypeInfo(refl::type_descriptor<T> td)
			: m_name(td.name)
		{
			if constexpr (requires(const YAML::Node& properties, WorldDependencies& out) { T::CollectDependencies(properties, out); })
			{
				m_collectDependencies = &T::CollectDependencies;
			}
			m_size = sizeof(T);
			m_alignment = alignof(T);
			m_bHasAmbiguousProperties = HasAmbiguousPropertyDeclarations<T>();
#if defined(SAILOR_WEBGPU)
			// Browser packages need component defaults but do not construct asset importers.
			if constexpr (IsBaseOf<Object, T> && IsBaseOf<IReflectable, T> && std::is_default_constructible_v<T>)
#else
			if constexpr (IsBaseOf<IReflectable, T> && std::is_default_constructible_v<T>)
#endif
			{
				m_getDefaultValues = &CaptureDefaultValues<T>;
			}
			m_appendValueTypes = [](YAML::Node& catalog, TSet<std::string>& types, TSet<std::string>& enums)
				{
					refl::util::for_each(refl::reflect<T>().members, [&](auto member)
						{
							if constexpr (is_writable(member))
							{
								using PropertyType = std::remove_cvref_t<decltype(get_reader(member)(std::declval<T&>()))>;
								AppendValueType<PropertyType>(catalog, types, enums);
							}
						});
				};
			if constexpr (refl::descriptor::has_attribute<Attributes::Asset>(td))
			{
				m_serializeAssetType = []()
					{
						constexpr const auto& asset =
							refl::descriptor::get_attribute<Attributes::Asset>(refl::reflect<T>());
						return asset.template Serialize<T>();
					};
			}

			T* empty = nullptr;// reinterpret_cast<T*>(_malloca(m_size));

			refl::util::for_each(refl::util::reflect_types(refl::descriptor::get_declared_base_types(td)), [&](auto base)
				{
					if (m_base.empty())
					{
						m_base = base.name.c_str();
					}
				});

			const auto propertyName = [](auto member) -> std::string_view
				{
					if constexpr (is_field(member) && !IsBaseOf<IReflectable, T>) return GetYamlFieldName(member);
					else return get_display_name(member);
				};

			for_each(td.members, [&](auto member)
				{
					if constexpr (is_writable(member) /* && is_readable(member)*/)
					{
						const std::string displayName(propertyName(member));

						if constexpr (is_field(member) || refl::descriptor::is_function(member))
						{
							using PropertyType = ::refl::trait::remove_qualifiers_t<decltype(get_reader(member)(*empty))>;

							m_props[displayName] = GetReflectedPropertyTypeName<PropertyType>();
							if constexpr (!refl::descriptor::has_attribute<Attributes::Transient>(member) &&
								!refl::descriptor::has_attribute<Attributes::Transient>(get_reader(member)))
							{
								if (auto read = DependencyReaderFor<PropertyType>())
								{
									m_assetProperties[displayName] = read;
								}
							}

							if constexpr (is_readable(member))
							{
								AddPropertyRange<PropertyType>(displayName, member);
							}
							else
							{
								constexpr auto reader = get_reader(member);
								if constexpr (
									refl::descriptor::has_attribute<Attributes::Range>(member) &&
									refl::descriptor::has_attribute<Attributes::Range>(reader))
								{
									constexpr const auto& memberRange =
										refl::descriptor::get_attribute<Attributes::Range>(decltype(member){});
									constexpr const auto& readerRange =
										refl::descriptor::get_attribute<Attributes::Range>(decltype(reader){});
									static_assert(
										memberRange.m_min == readerRange.m_min &&
										memberRange.m_max == readerRange.m_max,
										"Getter and setter Attributes::Range bounds must match");
								}

								if constexpr (refl::descriptor::has_attribute<Attributes::Range>(member))
								{
									AddPropertyRange<PropertyType>(displayName, member);
								}
								else
								{
									AddPropertyRange<PropertyType>(displayName, reader);
								}
							}
						}
					}
				});

			for_each(td.members, [&](auto member)
				{
					if constexpr (is_readable(member) &&
						!refl::descriptor::has_attribute<Attributes::Transient>(member))
					{
						const std::string name(propertyName(member));
						if (!m_props.ContainsKey(name)) m_readOnlyProperties.AddUnique(name);
					}
				});
		}

		friend class ReflectedData;
		friend class Reflection;
	};

	class SAILOR_SHARED_API ReflectedData final : public IYamlSerializable
	{
	public:

		virtual YAML::Node Serialize() const;
		virtual void Deserialize(const YAML::Node& inData);

		const TypeInfo& GetTypeInfo() const { return *m_typeInfo; }
		const std::string& GetTypeName() const { return m_typeInfo ? m_typeInfo->Name() : m_unresolvedTypeName; }
		const TMap<std::string, YAML::Node>& GetProperties() const { return m_properties; }
		TMap<std::string, YAML::Node> GetOverrideProperties() const;
		bool IsValid() const { return m_typeInfo != nullptr; }

		bool operator==(const ReflectedData& rhs) const;

		ReflectedData DiffTo(const ReflectedData& rhs) const;

	private:

		// TODO: Rethink the approach with raw pointer
		const TypeInfo* m_typeInfo{};
		std::string m_unresolvedTypeName;

		// We store all properties already serialized to YAML to simplify the coding
		// Ideally we need to introduce Proxies, that store the properties, without 
		// binding to specific serialization format
		TMap<std::string, YAML::Node> m_properties{};

		friend class Reflection;
	};

#if defined(_MSC_VER)
# pragma warning(pop)
#endif

	template<typename TPropertyType>
	__forceinline TPropertyType IReflectable::ResolveObject(const YAML::Node& node, const TMap<InstanceId, ObjectPtr>& resolveContext,
		bool bImmediate, bool& outHasReference)
	{
		using ElementType = TemplateParameter_t<TPropertyType>;

		outHasReference = false;
		TPropertyType v{};
		if (FileId fileId = FileId::FromReference(node))
		{
			outHasReference = true;
			v = ResolveAssetDependency(fileId, bImmediate).DynamicCast<ElementType>();
		}

		if (node.IsMap() && node["instanceId"])
		{
			InstanceId instanceId = node["instanceId"].as<InstanceId>();

			if (instanceId)
			{
				outHasReference = true;
				check(!v);

				if (resolveContext.ContainsKey(instanceId))
				{
					if (auto objPtr = resolveContext[instanceId])
					{
						v = objPtr.DynamicCast<ElementType>();
					}
				}
				else if (auto objPtr = ResolveExternalDependency(instanceId, resolveContext))
				{
					v = objPtr.DynamicCast<ElementType>();
				}
			}
		}

		return v;
	}

	template<typename T>
	bool IReflectable::ResolveRefs_Impl(T* ptr, const ReflectedData& reflection, const TMap<InstanceId, ObjectPtr>& resolveContext, bool bImmediate)
	{
		bool bResolved = true;
		for_each(refl::reflect<T>().members, [&](auto member)
			{
				if constexpr (is_writable(member))
				{
					const std::string displayName = get_display_name(member);
					if (reflection.GetProperties().ContainsKey(displayName))
					{
						const YAML::Node& node = reflection.GetProperties()[displayName];
						if (node.IsDefined())
						{
							if constexpr (is_field(member))
							{
								using PropertyType = ::refl::trait::remove_qualifiers_t<decltype(member(*ptr))>;
								if constexpr (Sailor::IsObjectPtr<PropertyType>)
								{
									if (node.IsNull())
									{
										member(*ptr) = PropertyType();
									}
									else
									{
										bool bHasReference = false;
										auto resolved = ResolveObject<PropertyType>(node, resolveContext, bImmediate, bHasReference);
										bResolved &= !bHasReference || (bool)resolved;

										member(*ptr) = resolved;
									}
								}
							}
							else if constexpr (refl::descriptor::is_function(member))
							{
								using PropertyType = ::refl::trait::remove_qualifiers_t<decltype(get_reader(member)(*ptr))>;
								if constexpr (Sailor::IsObjectPtr<PropertyType>)
								{
									if (node.IsNull())
									{
										member(*ptr, PropertyType());
									}
									else
									{
										bool bHasReference = false;
										auto resolved = ResolveObject<PropertyType>(node, resolveContext, bImmediate, bHasReference);
										bResolved &= !bHasReference || (bool)resolved;

										member(*ptr, resolved);
									}
								}
							}
						}
					}
				}
			});

		return bResolved;
	}

	template<typename T>
	void IReflectable::ApplyReflection_Impl(T* ptr, const ReflectedData& reflection)
	{
		for_each(refl::reflect<T>().members, [&](auto member)
			{
				if constexpr (is_writable(member))
				{
					const std::string displayName = get_display_name(member);
					if (reflection.GetProperties().ContainsKey(displayName))
					{
						const YAML::Node& node = reflection.GetProperties()[displayName];
						if (node.IsDefined())
						{
							if constexpr (is_field(member))
							{
								using PropertyType = ::refl::trait::remove_qualifiers_t<decltype(member(*ptr))>;
								if constexpr (!Sailor::IsObjectPtr<PropertyType>)
								{
									member(*ptr) = node.as<PropertyType>();
								}
							}
							else if constexpr (refl::descriptor::is_function(member))
							{
								using PropertyType = ::refl::trait::remove_qualifiers_t<decltype(get_reader(member)(*ptr))>;
								if constexpr (!Sailor::IsObjectPtr<PropertyType>)
								{
									member(*ptr, node.as<PropertyType>());
								}
							}
						}
					}
				}
			});
	}

	namespace Internal
	{
		extern TUniquePtr<TConcurrentMap<std::string, ReflectedData, 32u, ERehashPolicy::Never>> g_pCdos;
		extern TUniquePtr<TConcurrentMap<std::string, std::function<IReflectable* (void*)>>> g_pPlacementFactoryMethods;
		extern TUniquePtr<TConcurrentMap<std::string, const TypeInfo*>> g_pReflectionTypes;
		extern Memory::ObjectAllocatorPtr g_cdoAllocator;
	}

	class SAILOR_API Reflection
	{
	public:

		using TPlacementFactoryMethod = std::function<IReflectable* (void*)>;

		struct WorkspaceTypeRegistration
		{
			const TypeInfo* m_typeInfo{};
			TPlacementFactoryMethod m_placementFactory;
			ReflectedData m_defaultObject;
			size_t m_alignment = 8;
		};

		static YAML::Node ExportEngineTypes();
		static YAML::Node ExportTypes(const TVector<const TypeInfo*>& types);
		static bool PrepareTypeCatalog(YAML::Node metadata, TSet<std::string> registeredTypes,
			ReflectedTypeCatalog& outCatalog, std::string& outError);
		static bool MergeTypeMetadata(const YAML::Node& engineMetadata, const ReflectedTypeCatalog& workspace,
			YAML::Node& outMetadata, std::string& outError);

		static void RegisterFactoryMethod(const TypeInfo& type, TPlacementFactoryMethod placementNew);
		static void RegisterType(const std::string& typeName, const TypeInfo* pType);
		static bool RegisterWorkspaceTypes(
			const std::string& owner,
			TVector<WorkspaceTypeRegistration>&& registrations,
			std::string& outError);
		static size_t UnregisterWorkspaceTypes(const std::string& owner);
		static bool IsWorkspaceTypeRegistered(const std::string& typeName);
		static size_t GetNumWorkspaceTypes(const std::string& owner);
		static const TypeInfo* TryGetTypeByName(const std::string& typeName);
		static ReflectedData CreateReflectedData(const TypeInfo& type, const YAML::Node& properties);

		template<typename T>
		static void RegisterCDO(const TypeInfo& pType)
		{
			if (IsEngineAutoRegistrationSuppressed())
			{
				return;
			}

			std::string typeName = pType.Name();

			auto cdo = CreateCDO(pType);

			StoreCDO(typeName, Reflection::ReflectCDO<T>(cdo.DynamicCast<T>().GetRawPtr()));

			// We don't store CDOs
			cdo.ForcelyDestroyObject();
		}

		static const TypeInfo& GetTypeByName(const std::string& typeName);

		template<typename T = Object>
		static const ReflectedData& GetCDO(TObjectPtr<T> objPtr) requires IsBaseOf<IReflectable, T>&& IsBaseOf<Object, T> { return GetCDO(objPtr->GetTypeInfo().Name()); }

		static const ReflectedData& GetCDO(const std::string& typeName);

		template<typename T = Object>
		static TObjectPtr<T> CreateObject(const TypeInfo& type, Memory::ObjectAllocatorPtr pAllocator) requires IsBaseOf<IReflectable, T>&& IsBaseOf<Object, T>
		{
			auto ptr = pAllocator->Allocate(type.Size(), GetObjectAlignment(type.Name()));
			if (ptr == nullptr || !ConstructObject(type.Name(), ptr))
			{
				if (ptr != nullptr)
				{
					pAllocator->Free(ptr);
				}
				return TObjectPtr<T>();
			}

			TObjectPtr<T> pRes(reinterpret_cast<T*>(ptr), pAllocator);
			return pRes;
		}

		template<typename T>
		static ReflectedData ReflectStatic(const T* ptr) requires IsBaseOf<IReflectable, T>
		{
			ReflectedData reflection;
			reflection.m_typeInfo = &ptr->GetTypeInfo();

			for_each(refl::reflect(*ptr).members, [&](auto member)
				{
					if constexpr (is_readable(member) && !refl::descriptor::has_attribute<Attributes::Transient>(member))
					{
						//using PropertyType = decltype(member(*ptr));
						const std::string displayName = get_display_name(member);
						reflection.m_properties[displayName] = member(*ptr);
					}
				});

			return reflection;
		}

		static bool ApplyReflection(IReflectable* ptr, const ReflectedData& reflection)
		{
			if (ptr->GetTypeInfo() != reflection.GetTypeInfo())
			{
				return false;
			}

			ptr->ApplyReflection(reflection);
			return true;
		}

	private:

		static size_t GetObjectAlignment(const std::string& typeName);
		static bool ConstructObject(const std::string& typeName, void* destination);
		static void SetEngineAutoRegistrationSuppressed(bool suppressed);
		static bool IsEngineAutoRegistrationSuppressed();

		friend class Workspace::WorkspaceModuleManager;

		template<typename TEnum, TEnum... allowed>
		static YAML::Node ReflectEnumValues()
		{
			YAML::Node res;
			TVector<std::string_view> values;
			for (const auto& [value, name] : magic_enum::enum_entries<TEnum>())
			{
				if (sizeof...(allowed) == 0 || ((value == allowed) || ...))
				{
					values.Add(name);
				}
			}

			std::string enumName = TypeInfo::GetReflectedEnumTypeName<TEnum>();
			res[enumName] = values;

			return res;
		}

		static ComponentPtr CreateCDO(const TypeInfo& pType);
		static void StoreCDO(const std::string& typeName, ReflectedData&& reflectedCdo);

		friend class TypeInfo;

		template<typename T>
		static ReflectedData ReflectCDO(const T* ptr) requires IsBaseOf<IReflectable, T>
		{
			ReflectedData reflection;
			reflection.m_typeInfo = &ptr->GetTypeInfo();

			for_each(refl::reflect(*ptr).members, [&](auto member)
				{
					if constexpr (is_readable(member) &&
						!refl::descriptor::has_attribute<Attributes::Transient>(member) &&
						!refl::descriptor::has_attribute<Attributes::SkipCDO>(member))
					{
						//using PropertyType = decltype(member(*ptr));
						const std::string displayName = get_display_name(member);
						reflection.m_properties[displayName] = member(*ptr);
					}
				});

			return reflection;
		}
	};

	template<typename T>
	const YAML::Node* TypeInfo::CaptureDefaultValues()
	{
		static const YAML::Node defaults = []
			{
				T object{};
				return YAML::Node(Reflection::ReflectCDO(&object).GetProperties());
			}();
		return &defaults;
	}
}

namespace Sailor::Utils
{
	SAILOR_API bool TryGetComponentInstanceId(
		const ReflectedData& reflection,
		InstanceId& outInstanceId,
		std::string& outDiagnostic);
}

REFL_AUTO(
	type(Sailor::IReflectable)
)
