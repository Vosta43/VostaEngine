#include "vepch.h"
#include "BakeService.h"

#include <cstring>

#include "Core/Log.h"
#include "Renderer/Preprocess/IBLBaker.h"
#include "Renderer/Preprocess/AtmosphereBaker.h"
#include "Renderer/Preprocess/AtmosphereSkyBaker.h"
#include "Renderer/Preprocess/WorleyNoiseBaker.h"
#include "Renderer/Preprocess/WeatherMapBaker.h"

#include <glm.hpp>

namespace ve {

    BakeService& BakeService::get() {
        static BakeService instance;
        return instance;
    }

    Ref<Texture2D> BakeService::getBRDFLUT() {
        if (!m_brdfLUT) {
            m_brdfLUT = IBLBaker::bakeBRDFLUT();
            if (!m_brdfLUT) {
                VE_CORE_ERROR_PRINT("%s", "BakeService: BRDF LUT bake failed, specular IBL will be missing");
            }
        }
        return m_brdfLUT;
    }

    void BakeService::setSkybox(const Ref<TextureCubeMap>& skybox) {
        if (!skybox || skybox == m_skybox) return;

        m_skybox = skybox;
        VE_CORE_SUCCESS_PRINT("%s", "BakeService: skybox changed, re-baking IBL...");
        m_irradianceMap = IBLBaker::bakeIrradianceMap(skybox);
        m_prefilteredEnvMap = IBLBaker::bakePrefilteredEnvMap(skybox);
        if (!m_irradianceMap) m_irradianceMap = skybox;
        if (!m_prefilteredEnvMap) m_prefilteredEnvMap = skybox;
    }

    Ref<TextureCubeMap> BakeService::getIrradianceMap() const {
        return m_irradianceMap;
    }

    Ref<TextureCubeMap> BakeService::getPrefilteredEnvMap() const {
        return m_prefilteredEnvMap;
    }

    Ref<TextureCubeMap> BakeService::ensureAtmosphereSky(
        const AtmosphereParams& params,
        const SpaceBackgroundParams* space,
        const Ref<Texture2D>& transmittance,
        const Ref<Texture3D>& scattering,
        const Ref<Texture3D>& mieScattering,
        const Ref<Texture3D>& multipleScattering,
        const glm::vec3& cameraPlanetRel) {

        // Nothing to bake until the async scattering LUTs have arrived.
        if (!transmittance || !scattering || !mieScattering || !multipleScattering) {
            return m_atmSky;
        }

        const glm::vec3 sunDir = glm::normalize(params.sunDirection);

        AtmosphereParams key = params;
        key.sunDirection = glm::vec3(0.0f);
        key.exposure = 0.0f;

        // A disabled component is the same sky as no component at all.
        const SpaceBackgroundParams* activeSpace =
            (space && space->enabled) ? space : nullptr;

        const bool spaceDirty = activeSpace
            ? (!m_hasCachedAtmSkySpace
               || memcmp(activeSpace, &m_cachedAtmSkySpace, sizeof(SpaceBackgroundParams)) != 0)
            : m_hasCachedAtmSkySpace;

        constexpr float kSunCosEpsilon = 0.9999619f;  // ~0.5 degrees
        bool dirty = !m_hasCachedAtmSky
            || memcmp(&key, &m_cachedAtmSkyParams, sizeof(AtmosphereParams)) != 0
            || glm::dot(sunDir, m_cachedAtmSkySunDir) < kSunCosEpsilon
            || spaceDirty;
        if (!dirty) return m_atmSky;

        // 128 px per face gives the specular prefilter a horizon crisp enough to
        // read on water; the sky is smooth, so the diffuse convolution that shares
        // this cubemap costs the same either way.
        Ref<TextureCubeMap> sky = AtmosphereSkyBaker::bakeSkyCubemap(
            params, transmittance, scattering, mieScattering, multipleScattering,
            activeSpace, cameraPlanetRel, 128);
        if (!sky) return m_atmSky;

        m_atmSky = sky;
        m_cachedAtmSkyParams = key;
        m_cachedAtmSkySunDir = sunDir;
        m_hasCachedAtmSky = true;
        if (activeSpace) {
            m_cachedAtmSkySpace = *activeSpace;
            m_hasCachedAtmSkySpace = true;
        } else {
            m_hasCachedAtmSkySpace = false;
        }
        return m_atmSky;
    }

    Ref<TextureCubeMap> BakeService::getAtmosphereIrradianceMap(
        const AtmosphereParams& params,
        const SpaceBackgroundParams* space,
        const Ref<Texture2D>& transmittance,
        const Ref<Texture3D>& scattering,
        const Ref<Texture3D>& mieScattering,
        const Ref<Texture3D>& multipleScattering,
        const glm::vec3& cameraPlanetRel) {

        Ref<TextureCubeMap> sky = ensureAtmosphereSky(
            params, space, transmittance, scattering, mieScattering, multipleScattering, cameraPlanetRel);
        if (!sky) return m_atmIrradiance;
        if (sky == m_irradianceSourceSky && m_atmIrradiance) return m_atmIrradiance;

        Ref<TextureCubeMap> irradiance = IBLBaker::bakeIrradianceMap(sky);
        if (!irradiance) return m_atmIrradiance;

        m_atmIrradiance = irradiance;
        m_irradianceSourceSky = sky;

        VE_CORE_SUCCESS_PRINT("BakeService: atmosphere irradiance re-baked%s",
            (space && space->enabled) ? " (with space background)" : "");
        return m_atmIrradiance;
    }

    Ref<TextureCubeMap> BakeService::getAtmospherePrefilteredEnvMap(
        const AtmosphereParams& params,
        const SpaceBackgroundParams* space,
        const Ref<Texture2D>& transmittance,
        const Ref<Texture3D>& scattering,
        const Ref<Texture3D>& mieScattering,
        const Ref<Texture3D>& multipleScattering,
        const glm::vec3& cameraPlanetRel) {

        Ref<TextureCubeMap> sky = ensureAtmosphereSky(
            params, space, transmittance, scattering, mieScattering, multipleScattering, cameraPlanetRel);
        if (!sky) return m_atmPrefilteredEnv;
        if (sky == m_prefilteredSourceSky && m_atmPrefilteredEnv) return m_atmPrefilteredEnv;

        Ref<TextureCubeMap> prefiltered = IBLBaker::bakePrefilteredEnvMap(sky);
        if (!prefiltered) return m_atmPrefilteredEnv;

        m_atmPrefilteredEnv = prefiltered;
        m_prefilteredSourceSky = sky;

        VE_CORE_SUCCESS_PRINT("%s", "BakeService: atmosphere prefiltered env re-baked");
        return m_atmPrefilteredEnv;
    }

    Ref<TextureCubeMap> BakeService::getSpaceIrradianceMap(const SpaceBackgroundParams& space) {

        bool dirty = !m_hasCachedSpaceIrradiance
            || memcmp(&space, &m_cachedSpaceParams, sizeof(SpaceBackgroundParams)) != 0;
        if (!dirty) return m_spaceIrradiance;

        Ref<TextureCubeMap> sky = AtmosphereSkyBaker::bakeSpaceSkyCubemap(space);
        if (!sky) return m_spaceIrradiance;

        Ref<TextureCubeMap> irradiance = IBLBaker::bakeIrradianceMap(sky);
        if (!irradiance) return m_spaceIrradiance;

        m_spaceIrradiance = irradiance;
        m_cachedSpaceParams = space;
        m_hasCachedSpaceIrradiance = true;

        VE_CORE_SUCCESS_PRINT("%s", "BakeService: space irradiance re-baked");
        return m_spaceIrradiance;
    }

    Ref<Texture2D> BakeService::getTransmittanceLUT(const AtmosphereParams& params) {
        if (!m_hasCachedAtmosphere ||
            memcmp(&m_cachedAtmosphereParams, &params, sizeof(AtmosphereParams)) != 0) {
            m_cachedAtmosphereParams = params;
            m_hasCachedAtmosphere = true;
            m_transmittanceTexture = AtmosphereBaker::bakeTransmittanceLUT(params);
        }
        return m_transmittanceTexture;
    }

    Ref<Texture3D> BakeService::getScatteringLUT(const AtmosphereParams& params) {
        // The sun direction and exposure do not reach the LUT (the bake uses a
        // fixed mu_s range), so they are excluded from the key -- otherwise a
        // moving sun would re-bake the sky continuously.
        AtmosphereParams key = params;
        key.sunDirection = glm::vec3(0.0f);
        key.exposure = 0.0f;

        const bool matches =
            m_scatteringTexture && memcmp(&key, &m_cachedScatteringParams, sizeof(AtmosphereParams)) == 0;
        if (matches) return m_scatteringTexture;

        // A bake is already in flight: keep serving the previous sky rather than
        // returning null and rendering black while it lands.
        if (m_pendingScattering.task) return m_scatteringTexture;

        m_cachedScatteringParams = key;
        m_pendingScattering = JobSystem::get().schedule([params] {
            return AtmosphereBaker::computeScatteringData(params);
        }, {});
        return m_scatteringTexture;
    }

    Ref<Texture3D> BakeService::getMieScatteringLUT(const AtmosphereParams& params) {
        // Both textures come out of the same bake; asking for the Rayleigh pair
        // is what drives it.
        getScatteringLUT(params);
        return m_mieScatteringTexture;
    }

    Ref<Texture3D> BakeService::getMultipleScatteringLUT(const AtmosphereParams& params) {
        AtmosphereParams key = params;
        key.sunDirection = glm::vec3(0.0f);
        key.exposure = 0.0f;

        const bool matches =
            m_multipleScatteringTexture && memcmp(&key, &m_cachedMultipleParams, sizeof(AtmosphereParams)) == 0;
        if (matches) return m_multipleScatteringTexture;
        if (m_pendingMultipleScattering.task) return m_multipleScatteringTexture;

        m_cachedMultipleParams = key;
        m_pendingMultipleScattering = JobSystem::get().schedule([params] {
            return AtmosphereBaker::computeMultipleScatteringData(params);
        }, {});
        return m_multipleScatteringTexture;
    }

    bool BakeService::hasAtmosphereLUTs() const {
        return m_scatteringTexture && m_mieScatteringTexture && m_multipleScatteringTexture;
    }

    const CloudTextures& BakeService::getCloudTextures() {
        if (!m_clouds.noise && !m_pendingCloudNoise.task)
            m_pendingCloudNoise = JobSystem::get().schedule([] {
                return WorleyNoiseBaker::computeMultiOctave(8, 128, 0, 4);
            }, {});
        if (!m_clouds.detail && !m_pendingCloudDetail.task)
            m_pendingCloudDetail = JobSystem::get().schedule([] {
                return WorleyNoiseBaker::computeDetailWorley(4, 64, 1, 3);
            }, {});
        if (!m_clouds.warp && !m_pendingCloudWarp.task)
            m_pendingCloudWarp = JobSystem::get().schedule([] {
                return WorleyNoiseBaker::computeWarp(4, 64, 2);
            }, {});
        if (!m_clouds.weatherMap && !m_pendingCloudWeather.task)
            m_pendingCloudWeather = JobSystem::get().schedule([] {
                return WeatherMapBaker::compute(512, 4, 3);
            }, {});
        return m_clouds;
    }

    bool BakeService::isAtmosphereReady() {
        return m_transmittanceTexture && m_scatteringTexture
            && m_mieScatteringTexture && m_multipleScatteringTexture;
    }

    void BakeService::update() {
        if (m_pendingScattering.task && m_pendingScattering.task->done.load()) {
            const ScatteringLUTData& data = m_pendingScattering.future.get();
            AtmosphereBaker::ScatteringLUTPair pair = AtmosphereBaker::buildScatteringTextures(data);
            m_scatteringTexture = pair.rayleighTexture;
            m_mieScatteringTexture = pair.mieTexture;
            m_pendingScattering = {};
        }
        if (m_pendingMultipleScattering.task && m_pendingMultipleScattering.task->done.load()) {
            m_multipleScatteringTexture = AtmosphereBaker::buildMultipleScatteringTexture(m_pendingMultipleScattering.future.get());
            m_pendingMultipleScattering = {};
        }
        if (m_pendingCloudNoise.task && m_pendingCloudNoise.task->done.load()) {
            m_clouds.noise = WorleyNoiseBaker::buildMultiOctave(128, m_pendingCloudNoise.future.get());
            m_clouds.worleyCells = 8.0f;
            m_pendingCloudNoise = {};
        }
        if (m_pendingCloudDetail.task && m_pendingCloudDetail.task->done.load()) {
            m_clouds.detail = WorleyNoiseBaker::buildDetailWorley(64, m_pendingCloudDetail.future.get());
            m_clouds.detailCells = 4.0f;
            m_pendingCloudDetail = {};
        }
        if (m_pendingCloudWarp.task && m_pendingCloudWarp.task->done.load()) {
            m_clouds.warp = WorleyNoiseBaker::buildWarp(64, m_pendingCloudWarp.future.get());
            m_clouds.warpCells = 4.0f;
            m_pendingCloudWarp = {};
        }
        if (m_pendingCloudWeather.task && m_pendingCloudWeather.task->done.load()) {
            m_clouds.weatherMap = WeatherMapBaker::build(512, m_pendingCloudWeather.future.get());
            m_pendingCloudWeather = {};
        }
    }

}
