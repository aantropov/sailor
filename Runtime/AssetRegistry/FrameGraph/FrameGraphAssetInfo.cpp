#include "FrameGraphAssetInfo.h"
#include "FrameGraphImporter.h"
#include "AssetRegistry/AssetInfo.h"
#include "AssetRegistry/AssetRegistry.h"
#include <filesystem>
#include <fstream>
#include "Core/Utils.h"
#include "Core/Reflection.h"
#include <iostream>

using namespace Sailor;

FrameGraphAssetInfoHandler::FrameGraphAssetInfoHandler(AssetRegistry* assetRegistry)
{
	assetRegistry->RegisterAssetInfoHandler(GetAssetInfoExtensions<FrameGraphAssetInfo>(), this);
}

void FrameGraphAssetInfoHandler::GetDefaultMeta(YAML::Node& outDefaultYaml) const
{
	FrameGraphAssetInfo defaultObject;
	outDefaultYaml = defaultObject.Serialize();
}

AssetInfoPtr FrameGraphAssetInfoHandler::CreateAssetInfo() const
{
	return new FrameGraphAssetInfo();
}

IAssetFactory* FrameGraphAssetInfoHandler::GetFactory()
{
	return App::GetSubmodule<FrameGraphImporter>();
}

IAssetInfoHandler* FrameGraphAssetInfo::GetHandler()
{
	return App::GetSubmodule<FrameGraphAssetInfoHandler>();
}
