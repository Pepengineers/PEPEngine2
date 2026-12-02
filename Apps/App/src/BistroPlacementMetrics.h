#pragma once

#include <string_view>

namespace BistroPlacement
{
    inline std::string_view OperationId(std::string_view packet)
    {
        constexpr std::string_view GrassInteraction = "grass interaction version ";
        return packet.substr(0, GrassInteraction.size()) == GrassInteraction ? "grass interaction" : packet;
    }

    inline std::string_view PublicationRole(std::string_view packet)
    {
        const auto has = [&](std::string_view text) { return packet.find(text) != std::string_view::npos; };
        if (has("reflection probe") || packet.compare(0, 6, "probe ") == 0) return "ReflectionProbes";
        if (has("local shadow") || has("shadow owner")) return "Local shadows";
        if (has("CSM") || has("sun atlas")) return "SunShadowAdapter";
        if (has("XeGTAO") || has("CACAO") || has("HBAO") || has("SSAO") ||
            has(" AO ") || packet.compare(0, 3, "AO ") == 0) return "AOAdapter";
        if (has("light grid") || has("LightGrid")) return "LightGridAdapter";
        if (has("particle") && !has("water")) return "ParticleAdapter";
        if (has("water")) return "WaterAdapter";
        if (has("wind") || has("ProjectedGrid")) return "GrassWindAdapter";
        if (has("cloud picture") || has("CloudPicture")) return "CloudPictureAdapter";
        if (has("volumetric clouds")) return "VolumetricCloudsAdapter";
        if (has("SkyView")) return "SkyViewAdapter";
        if (has("aerial pair") || has("Aerial Perspective")) return "AerialPerspectiveAdapter";
        if (has("Atrium") || has("NEON DISTRICT")) return "AtriumCanvasAdapter";
        if (has("Terrace") || has("ASTRA")) return "TerraceCanvasAdapter";
        if (has("HUD")) return "GameHUDAdapter";
        if (has("WBOIT") || has("transparent RGB/transmittance")) return "TransparencyAdapter";
        if (has("post")) return "PostAdapter";
        return {};
    }
}
