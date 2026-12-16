#include "core/DialogueOptions.h"

namespace DSD
{
	namespace
	{
		constexpr auto kPrompt = TypeOf("INFO RNAM");
		constexpr auto kResponse = TypeOf("INFO NAM1");
		constexpr auto kTopicName = TypeOf("DIAL FULL");

		[[nodiscard]] const Entry* Filter(const Entry* a_entry, EntryFilter a_filter)
		{
			return a_entry && (!a_filter || a_filter(*a_entry)) ? a_entry : nullptr;
		}
	}

	std::string_view OptionSourceName(OptionSource a_source) noexcept
	{
		switch (a_source) {
		case OptionSource::kInfoRnam:
			return "INFO RNAM";
		case OptionSource::kInfoNam1:
			return "INFO NAM1";
		case OptionSource::kDialFull:
			return "DIAL FULL";
		default:
			return "none";
		}
	}

	OptionHit FindInfoPrompt(const TranslationStore& a_store, std::span<const InfoLink> a_chain, EntryFilter a_filter)
	{
		for (const auto& link : a_chain) {
			if (link.formID == 0) {
				continue;
			}
			auto entry = Filter(a_store.Find(kPrompt, link.formID, 1), a_filter);
			if (!entry) {
				entry = Filter(a_store.Find(kPrompt, link.formID, 0), a_filter);
			}
			if (entry) {
				return { entry, OptionSource::kInfoRnam, link.formID };
			}
		}
		return {};
	}

	OptionHit FindInfoResponse(const TranslationStore& a_store, std::span<const InfoLink> a_chain, EntryFilter a_filter)
	{
		for (const auto& link : a_chain) {
			if (link.formID == 0 || !link.hasResponses) {
				continue;
			}
			// The first INFO that owns responses is the owner; a later one in the chain is never tried
			if (const auto entry = Filter(a_store.Find(kResponse, link.formID, link.responseID), a_filter)) {
				return { entry, OptionSource::kInfoNam1, link.formID };
			}
			return {};
		}
		return {};
	}

	OptionHit ResolveWheelOption(const TranslationStore& a_store, std::span<const InfoLink> a_chain, std::uint32_t a_topicFormID, EntryFilter a_filter)
	{
		if (const auto hit = FindInfoPrompt(a_store, a_chain, a_filter)) {
			return hit;
		}
		if (a_topicFormID != 0) {
			// Same index rule as the name writer: xTranslator exports FULL with index 1
			auto entry = Filter(a_store.Find(kTopicName, a_topicFormID, 1), a_filter);
			if (!entry) {
				entry = Filter(a_store.Find(kTopicName, a_topicFormID, 0), a_filter);
			}
			if (entry) {
				return { entry, OptionSource::kDialFull, a_topicFormID };
			}
		}
		return {};
	}

	XdiOption ResolveXdiOption(const TranslationStore& a_store, std::span<const InfoLink> a_chain, EntryFilter a_filter)
	{
		return { FindInfoPrompt(a_store, a_chain, a_filter), FindInfoResponse(a_store, a_chain, a_filter) };
	}
}
