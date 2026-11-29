// Copyright (c) 2026 Hapbeat. MIT License.
using UnrealBuildTool;

public class HapbeatSDK : ModuleRules
{
	public HapbeatSDK(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"Sockets",
			"Networking",
			"DeveloperSettings", // UHapbeatConfig : UDeveloperSettings (Project Settings page)
			"PhysicsCore",       // FBodyInstance read in the collision trigger's setup hint
			"Slate",             // in-game address-override panel (works in packaged builds, no UMG asset to author)
			"SlateCore",
			"UMG",               // UWidgetComponent, the world-space (VR) surface the same Slate panel can be handed to
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"Json",              // the FIRE table (UHapbeatDelivery)
		});

		// The project's FIRE table (UHapbeatDelivery::GetFireTablePath) is not an asset, so the cooker leaves
		// it out: stage it with the build when the project has one.
		if (Target.ProjectFile != null)
		{
			string FireTable = System.IO.Path.Combine(Target.ProjectFile.Directory.FullName,
				"Content", "Hapbeat", "FireTable", "HapbeatFireTable.json");
			if (System.IO.File.Exists(FireTable))
			{
				RuntimeDependencies.Add("$(ProjectDir)/Content/Hapbeat/FireTable/HapbeatFireTable.json", StagedFileType.UFS);
			}
		}

		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			// GetAdaptersAddresses (HapbeatNetInterfaces.cpp) is the only
			// documented way to read a per-address prefix length on Windows,
			// and it is what lets discovery use a subnet-directed broadcast
			// instead of 255.255.255.255 -- see DEC-054. Linux/macOS use
			// getifaddrs, which is in libc and needs no extra library.
			PublicSystemLibraries.Add("iphlpapi.lib");
		}
	}
}
