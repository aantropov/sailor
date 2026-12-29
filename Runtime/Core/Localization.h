#pragma once

#include "Core/Defines.h"
#include "Core/StringHash.h"
#include "Platform/FileSystem.h"
#include "Workspace/WorkspacePathEncoding.h"
#include <yaml-cpp/yaml.h>
#include <cstdlib>
#include <stdexcept>
#include <unordered_map>
#if defined(__APPLE__)
#include <CoreFoundation/CFLocale.h>
#include <CoreFoundation/CFArray.h>
#include <CoreFoundation/CFBundle.h>
#include <CoreFoundation/CFString.h>
#elif defined(_WIN32)
#include <Windows.h>
#endif

namespace Sailor
{
	// Plain UTF-8 YAML mappings. Keep one immutable instance with the content
	// that uses it, so references remain valid for the lifetime of that content.
	class Localization
	{
	public:
		static std::string SystemLocale()
		{
#if defined(__APPLE__)
			// A localized app can have a language preference of its own. A bare
			// executable has no native translations to match against its YAML.
			auto bundle = CFBundleGetMainBundle();
			auto locales = bundle ? CFBundleCopyBundleLocalizations(bundle) : nullptr;
			auto preferred = locales && CFArrayGetCount(locales) > 1 ?
				CFBundleCopyPreferredLocalizationsFromArray(locales) : CFLocaleCopyPreferredLanguages();
			if (locales)
			{
				CFRelease(locales);
			}
			if (preferred)
			{
				char name[128]{};
				const auto first = CFArrayGetCount(preferred) > 0 ?
					static_cast<CFStringRef>(CFArrayGetValueAtIndex(preferred, 0)) : nullptr;
				const bool ok = first && CFStringGetCString(first, name, sizeof(name), kCFStringEncodingUTF8);
				CFRelease(preferred);
				if (ok)
				{
					return name;
				}
			}
#elif defined(_WIN32)
			wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
			const int size = GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH);
			if (size > 1)
			{
				return std::string(name, name + size - 1);
			}
#else
			for (auto key : { "LC_ALL", "LC_MESSAGES", "LANG" })
			{
				if (const char* name = std::getenv(key); name && *name)
				{
					return name;
				}
			}
#endif
			return {};
		}

		explicit Localization(const std::filesystem::path& directory,
			std::string_view locale = SystemLocale(), std::string_view fallback = "en")
		{
			const auto base = Normalize(fallback);
			if (base.empty() || !Load(directory, base))
			{
				throw std::runtime_error("Missing fallback translation " + base);
			}

			// Load low to high priority so a regional file can contain only
			// overrides. A missing translation inherits the previous value.
			auto id = Normalize(locale);
			for (size_t end = 0; end < id.size();)
			{
				end = id.find('-', end + 1);
				const auto candidate = id.substr(0, end);
				if (candidate != base)
				{
					Load(directory, candidate);
				}
			}
		}

		[[nodiscard]] std::string_view Language() const { return m_language; }

		[[nodiscard]] const std::string* Find(std::string_view tag) const
		{
			const auto it = m_text.find(HashString(tag));
			return it == m_text.end() ? nullptr : &it->second;
		}

		[[nodiscard]] const std::string& Get(StringHash tag) const
		{
			const auto it = m_text.find(tag.GetHash());
			return it == m_text.end() ? tag.ToString() : it->second;
		}

	private:
		static std::string Normalize(std::string_view id)
		{
			std::string result;
			for (const char c : id.substr(0, id.find_first_of(".@")))
			{
				if (c == '-' || c == '_')
				{
					if (result.empty() || result.back() == '-')
					{
						return {};
					}
					result += '-';
				}
				else if (c >= 'A' && c <= 'Z')
				{
					result += char(c - 'A' + 'a');
				}
				else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
				{
					result += c;
				}
				else
				{
					return {};
				}
			}
			return result.ends_with('-') ? std::string{} : result;
		}

		bool Load(const std::filesystem::path& directory, const std::string& language)
		{
			const auto path = directory / Workspace::PathFromUtf8(language + ".yaml");
			std::string content;
			if (!FileSystem::ReadText(path, content))
			{
				return false;
			}
			const auto data = YAML::Load(content);
			if (!data.IsMap() || data.size() == 0)
			{
				throw std::runtime_error(Workspace::PathToUtf8(path) + " must contain tag/translation pairs");
			}
			std::unordered_map<uint64_t, std::string> entries;
			entries.reserve(data.size());
			for (const auto& pair : data)
			{
				if (!pair.first.IsScalar() || pair.first.Scalar().empty() || !pair.second.IsScalar() ||
					!entries.emplace(HashString(pair.first.Scalar()), pair.second.Scalar()).second)
				{
					throw std::runtime_error(Workspace::PathToUtf8(path) + " invalid or duplicate translation at line " +
						std::to_string(pair.first.Mark().line + 1));
				}
			}
			entries.merge(m_text);
			m_text.swap(entries);
			m_language = language;
			return true;
		}

		std::unordered_map<uint64_t, std::string> m_text;
		std::string m_language;
	};
}
