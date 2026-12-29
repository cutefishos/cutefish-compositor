// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/wp_color_management.h"

#include <color-management-v1-server-protocol.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <vector>

#include "base/signal.h"
#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "compositor/surface_observer.h"
#include "core/color_description.h"
#include "wayland/protocols/wl_output.h"
#include "wayland/server_util.h"

namespace cutefish::wayland {
namespace {

using compositor::Compositor;
using compositor::Surface;
using core::ColorDescription;
using core::ColorPrimaries;
using core::NamedPrimaries;
using core::TransferFunction;

constexpr uint32_t kManagerVersion = 1;
constexpr double kPrimaryScale = 1000000.0;
constexpr double kLuminanceScale = 10000.0;
constexpr double kPowerScale = 10000.0;

struct ManagerState {
    static constexpr size_t kMaxCachedIdentities = 256;

    Compositor *compositor = nullptr;
    uint32_t nextIdentity = 1;
    std::vector<std::pair<ColorDescription, uint32_t>> identities;

    bool isPinned(const ColorDescription &desc) const
    {
        if (desc == ColorDescription::srgb())
            return true;
        if (!compositor)
            return false;
        for (const auto &output : compositor->outputViews()) {
            if (output.colorDescription == desc)
                return true;
        }
        return false;
    }

    uint32_t identityFor(const ColorDescription &desc)
    {
        for (const auto &entry : identities) {
            if (entry.first == desc)
                return entry.second;
        }
        uint32_t id = nextIdentity++;
        if (id == 0)
            id = nextIdentity++;
        if (identities.size() >= kMaxCachedIdentities) {
            const auto evict = std::find_if(identities.begin(), identities.end(),
                                            [this](const auto &entry) {
                                                return !isPinned(entry.first);
                                            });
            if (evict != identities.end())
                identities.erase(evict);
        }
        identities.emplace_back(desc, id);
        return id;
    }
};

struct ManagerBinding {
    std::shared_ptr<ManagerState> state;
};

struct ImageDescription {
    ColorDescription description = ColorDescription::srgb();
    uint32_t identity = 0;
    bool ready = false;
    bool allowInfo = false;
};

int32_t encodeCoord(float v)
{
    return static_cast<int32_t>(std::lround(static_cast<double>(v) * kPrimaryScale));
}

void sendImageDescriptionInfo(wl_resource *infoResource, const ColorDescription &desc)
{
    const auto &p = desc.primaries;
    wp_image_description_info_v1_send_primaries(infoResource,
                                                encodeCoord(p.red.x), encodeCoord(p.red.y),
                                                encodeCoord(p.green.x), encodeCoord(p.green.y),
                                                encodeCoord(p.blue.x), encodeCoord(p.blue.y),
                                                encodeCoord(p.white.x), encodeCoord(p.white.y));
    switch (desc.namedPrimaries) {
    case NamedPrimaries::Srgb:
        wp_image_description_info_v1_send_primaries_named(infoResource,
                                                          WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
        break;
    case NamedPrimaries::DisplayP3:
        wp_image_description_info_v1_send_primaries_named(
                infoResource, WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3);
        break;
    case NamedPrimaries::Bt2020:
        wp_image_description_info_v1_send_primaries_named(infoResource,
                                                          WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
        break;
    case NamedPrimaries::Custom:
        break;
    }

    switch (desc.transferFunction) {
    case TransferFunction::Srgb:
        wp_image_description_info_v1_send_tf_named(infoResource,
                                                   WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
        break;
    case TransferFunction::Gamma22:
        wp_image_description_info_v1_send_tf_named(infoResource,
                                                   WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
        break;
    case TransferFunction::Linear:
        wp_image_description_info_v1_send_tf_named(
                infoResource, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR);
        break;
    case TransferFunction::Power:
        wp_image_description_info_v1_send_tf_power(
                infoResource,
                static_cast<uint32_t>(std::lround(static_cast<double>(desc.transferPower)
                                                  * kPowerScale)));
        break;
    }

    const uint32_t minLum = static_cast<uint32_t>(
            std::lround(static_cast<double>(desc.minLuminance) * kLuminanceScale));
    const uint32_t maxLum = static_cast<uint32_t>(std::lround(desc.maxLuminance));
    const uint32_t refLum = static_cast<uint32_t>(std::lround(desc.referenceLuminance));
    wp_image_description_info_v1_send_luminances(infoResource, minLum, maxLum, refLum);
    wp_image_description_info_v1_send_target_primaries(
            infoResource, encodeCoord(p.red.x), encodeCoord(p.red.y), encodeCoord(p.green.x),
            encodeCoord(p.green.y), encodeCoord(p.blue.x), encodeCoord(p.blue.y),
            encodeCoord(p.white.x), encodeCoord(p.white.y));
    wp_image_description_info_v1_send_target_luminance(infoResource, minLum, maxLum);
    wp_image_description_info_v1_send_done(infoResource);
    // The protocol specifies done as the destructor event for wp_image_description_info_v1.
    wl_resource_destroy(infoResource);
}

void destroyResource(wl_client *, wl_resource *resource)
{
    wl_resource_destroy(resource);
}

void imageDescriptionGetInformation(wl_client *client, wl_resource *resource, uint32_t id)
{
    auto *desc = getUserDataAs<ImageDescription>(resource);
    if (!desc->ready) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY,
                               "image description is not ready");
        return;
    }
    if (!desc->allowInfo) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION,
                               "image description does not allow get_information");
        return;
    }
    wl_resource *infoResource = wl_resource_create(client, &wp_image_description_info_v1_interface,
                                                   wl_resource_get_version(resource), id);
    if (!infoResource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(infoResource, nullptr, nullptr, nullptr);
    sendImageDescriptionInfo(infoResource, desc->description);
}

const struct wp_image_description_v1_interface imageDescriptionImplementation = {
        destroyResource,
        imageDescriptionGetInformation,
};

void createReadyImageDescription(wl_client *client, uint32_t version, uint32_t id,
                                 const ColorDescription &description, uint32_t identity,
                                 bool allowInfo)
{
    wl_resource *resource =
            wl_resource_create(client, &wp_image_description_v1_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    try {
        auto obj = std::make_unique<ImageDescription>();
        obj->description = description;
        obj->identity = identity;
        obj->ready = true;
        obj->allowInfo = allowInfo;
        setImplementation(resource, &imageDescriptionImplementation, std::move(obj));
        wp_image_description_v1_send_ready(resource, identity);
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(resource);
        wl_client_post_no_memory(client);
    }
}

void createFailedImageDescription(wl_client *client, uint32_t version, uint32_t id,
                                  uint32_t cause, const char *message)
{
    wl_resource *resource =
            wl_resource_create(client, &wp_image_description_v1_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    try {
        auto obj = std::make_unique<ImageDescription>();
        obj->ready = false;
        setImplementation(resource, &imageDescriptionImplementation, std::move(obj));
        wp_image_description_v1_send_failed(resource, cause, message);
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(resource);
        wl_client_post_no_memory(client);
    }
}

// --- wp_color_management_output_v1 ---

class ColorManagementOutput
{
public:
    ColorManagementOutput(std::shared_ptr<ManagerState> manager,
                          std::optional<std::string> outputName,
                          std::shared_ptr<compositor::CaptureSource> captureSource,
                          wl_resource *resource)
        : m_manager(std::move(manager))
        , m_outputName(std::move(outputName))
        , m_captureSource(std::move(captureSource))
        , m_resource(resource)
    {
        if (!m_captureSource || !m_captureSource->active) {
            m_outputName.reset();
            m_captureSource.reset();
            return;
        }
        m_lastDescription = currentDescription();
        m_captureSubscription = m_captureSource->changed.connect([this] {
            if (!m_captureSource || m_captureSource->active)
                return;
            // Once the bound wl_output is removed, stay permanently inert even if
            // another monitor is later hotplugged onto the same connector name.
            m_outputName.reset();
            m_captureSource.reset();
            m_captureSubscription.reset();
            m_viewsSubscription.reset();
            if (m_lastDescription) {
                m_lastDescription.reset();
                wp_color_management_output_v1_send_image_description_changed(m_resource);
            }
        });
        if (m_manager && m_manager->compositor && m_outputName) {
            m_viewsSubscription = m_manager->compositor->outputViewsChanged.connect([this] {
                if (!m_outputName || !m_captureSource || !m_captureSource->active)
                    return;
                const auto updated = currentDescription();
                if (!updated)
                    return;
                if (updated != m_lastDescription) {
                    m_lastDescription = updated;
                    wp_color_management_output_v1_send_image_description_changed(m_resource);
                }
            });
        }
    }

    std::optional<ColorDescription> currentDescription() const
    {
        if (!m_manager || !m_manager->compositor || !m_outputName || !m_captureSource
            || !m_captureSource->active)
            return std::nullopt;
        return m_manager->compositor->outputColorDescription(*m_outputName);
    }

    ManagerState *manager() const { return m_manager.get(); }

private:
    std::shared_ptr<ManagerState> m_manager;
    std::optional<std::string> m_outputName;
    std::shared_ptr<compositor::CaptureSource> m_captureSource;
    wl_resource *m_resource = nullptr;
    std::optional<ColorDescription> m_lastDescription;
    base::Subscription m_captureSubscription;
    base::Subscription m_viewsSubscription;
};

void outputGetImageDescription(wl_client *client, wl_resource *resource, uint32_t id)
{
    auto *output = getUserDataAs<ColorManagementOutput>(resource);
    const auto desc = output->currentDescription();
    const uint32_t version = wl_resource_get_version(resource);
    if (!desc) {
        createFailedImageDescription(client, version, id,
                                     WP_IMAGE_DESCRIPTION_V1_CAUSE_NO_OUTPUT,
                                     "associated output is no longer active");
        return;
    }
    createReadyImageDescription(client, version, id, *desc, output->manager()->identityFor(*desc),
                                true);
}

const struct wp_color_management_output_v1_interface outputImplementation = {
        destroyResource,
        outputGetImageDescription,
};

// --- wp_color_management_surface_v1 ---

class ColorManagementSurface : public compositor::SurfaceObserver
{
public:
    ColorManagementSurface(Surface *surface, wl_resource *resource)
        : m_surface(surface)
        , m_resource(resource)
    {
        surface->addSurfaceObserver(this);
        surface->setHasColorManagementSurface(true);
    }

    ~ColorManagementSurface() override
    {
        if (m_surface) {
            m_surface->removeSurfaceObserver(this);
            m_surface->setColorDescription(ColorDescription::srgb());
            m_surface->setHasColorManagementSurface(false);
        }
    }

    Surface *surface() const
    {
        if (!m_surface) {
            wl_resource_post_error(m_resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
                                   "the associated wl_surface was destroyed");
        }
        return m_surface;
    }

    void onSurfaceDestroying(Surface *surface) override
    {
        surface->removeSurfaceObserver(this);
        m_surface = nullptr;
    }

private:
    Surface *m_surface = nullptr;
    wl_resource *m_resource = nullptr;
};

void surfaceSetImageDescription(wl_client *, wl_resource *resource,
                                wl_resource *imageDescriptionResource, uint32_t renderIntent)
{
    auto *surface = getUserDataAs<ColorManagementSurface>(resource)->surface();
    if (!surface)
        return;
    if (renderIntent != WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL
        && renderIntent != WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_RENDER_INTENT,
                               "unsupported rendering intent");
        return;
    }
    auto *desc = (imageDescriptionResource
                  && wl_resource_instance_of(imageDescriptionResource,
                                             &wp_image_description_v1_interface,
                                             &imageDescriptionImplementation))
            ? getUserDataAs<ImageDescription>(imageDescriptionResource)
            : nullptr;
    if (!desc || !desc->ready) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_IMAGE_DESCRIPTION,
                               "image description is not ready");
        return;
    }
    surface->setColorDescription(desc->description);
}

void surfaceUnsetImageDescription(wl_client *, wl_resource *resource)
{
    auto *surface = getUserDataAs<ColorManagementSurface>(resource)->surface();
    if (!surface)
        return;
    surface->setColorDescription(ColorDescription::srgb());
}

const struct wp_color_management_surface_v1_interface surfaceImplementation = {
        destroyResource,
        surfaceSetImageDescription,
        surfaceUnsetImageDescription,
};

// --- wp_color_management_surface_feedback_v1 ---

class ColorManagementSurfaceFeedback : public compositor::SurfaceObserver
{
public:
    ColorManagementSurfaceFeedback(std::shared_ptr<ManagerState> manager, Surface *surface,
                                   wl_resource *resource)
        : m_manager(std::move(manager))
        , m_surface(surface)
        , m_resource(resource)
    {
        surface->addSurfaceObserver(this);
        m_lastIdentity = m_manager->identityFor(preferredDescription());
        if (m_manager && m_manager->compositor) {
            m_viewsSubscription = m_manager->compositor->outputViewsChanged.connect(
                    [this] { notifyIfChanged(); });
        }
    }

    ~ColorManagementSurfaceFeedback() override
    {
        if (m_surface)
            m_surface->removeSurfaceObserver(this);
    }

    Surface *surface() const
    {
        if (!m_surface) {
            wl_resource_post_error(m_resource,
                                   WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_ERROR_INERT,
                                   "the associated wl_surface was destroyed");
        }
        return m_surface;
    }

    ColorDescription preferredDescription() const
    {
        if (!m_manager || !m_manager->compositor || !m_surface)
            return ColorDescription::srgb();
        return m_manager->compositor->preferredColorDescriptionFor(m_surface);
    }

    ManagerState *manager() const { return m_manager.get(); }

    void onSurfaceDestroying(Surface *surface) override
    {
        surface->removeSurfaceObserver(this);
        m_surface = nullptr;
    }

    void onSurfaceCommit(Surface *) override { notifyIfChanged(); }

    void onScaleFactorChanged(Surface *) override { notifyIfChanged(); }

    void onOutputPlacementChanged(Surface *) override { notifyIfChanged(); }

private:
    void notifyIfChanged()
    {
        if (!m_surface || !m_manager)
            return;
        const uint32_t id = m_manager->identityFor(preferredDescription());
        if (id != m_lastIdentity) {
            m_lastIdentity = id;
            wp_color_management_surface_feedback_v1_send_preferred_changed(m_resource, id);
        }
    }

    std::shared_ptr<ManagerState> m_manager;
    Surface *m_surface = nullptr;
    wl_resource *m_resource = nullptr;
    uint32_t m_lastIdentity = 0;
    base::Subscription m_viewsSubscription;
};

void feedbackGetPreferred(wl_client *client, wl_resource *resource, uint32_t id)
{
    auto *feedback = getUserDataAs<ColorManagementSurfaceFeedback>(resource);
    if (!feedback->surface())
        return;
    const ColorDescription desc = feedback->preferredDescription();
    createReadyImageDescription(client, wl_resource_get_version(resource), id, desc,
                                feedback->manager()->identityFor(desc), true);
}

const struct wp_color_management_surface_feedback_v1_interface surfaceFeedbackImplementation = {
        destroyResource,
        feedbackGetPreferred,
        feedbackGetPreferred,
};

// --- wp_image_description_creator_params_v1 ---

struct ParamsCreator {
    std::shared_ptr<ManagerState> manager;
    ColorDescription description = ColorDescription::srgb();
    bool hasTf = false;
    bool hasPrimaries = false;
    std::optional<uint32_t> maxCll;
    std::optional<uint32_t> maxFall;
};

void paramsCreate(wl_client *client, wl_resource *resource, uint32_t id)
{
    auto *creator = getUserDataAs<ParamsCreator>(resource);
    if (!creator->hasTf || !creator->hasPrimaries) {
        wl_resource_post_error(resource,
                               WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET,
                               "both transfer function and primaries must be set");
        return;
    }
    if (creator->maxCll && creator->maxFall && *creator->maxFall > *creator->maxCll) {
        wl_resource_post_error(resource,
                               WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                               "max_fall must not exceed max_cll");
        return;
    }
    const uint32_t version = wl_resource_get_version(resource);
    if (!creator->description.primaries.isValid()) {
        createFailedImageDescription(client, version, id,
                                     WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED,
                                     "invalid color primaries");
    } else {
        const uint32_t identity = creator->manager->identityFor(creator->description);
        createReadyImageDescription(client, version, id, creator->description, identity, false);
    }
    wl_resource_destroy(resource);
}

void paramsSetTfNamed(wl_client *, wl_resource *resource, uint32_t tf)
{
    auto *creator = getUserDataAs<ParamsCreator>(resource);
    if (creator->hasTf) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "transfer function was already set");
        return;
    }
    switch (tf) {
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB:
        creator->description.transferFunction = TransferFunction::Srgb;
        break;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22:
        creator->description.transferFunction = TransferFunction::Gamma22;
        break;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR:
        creator->description.transferFunction = TransferFunction::Linear;
        break;
    default:
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                               "unsupported named transfer function");
        return;
    }
    creator->hasTf = true;
}

void paramsSetTfPower(wl_client *, wl_resource *resource, uint32_t eexp)
{
    auto *creator = getUserDataAs<ParamsCreator>(resource);
    if (creator->hasTf) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "transfer function was already set");
        return;
    }
    // Spec requires exponent in [1.0, 10.0] encoded as exponent * 10000.
    if (eexp < 10000 || eexp > 100000) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                               "transfer function power exponent out of [1.0, 10.0]");
        return;
    }
    creator->description.transferFunction = TransferFunction::Power;
    creator->description.transferPower = static_cast<float>(eexp / kPowerScale);
    creator->hasTf = true;
}

void paramsSetPrimariesNamed(wl_client *, wl_resource *resource, uint32_t primaries)
{
    auto *creator = getUserDataAs<ParamsCreator>(resource);
    if (creator->hasPrimaries) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "primaries were already set");
        return;
    }
    switch (primaries) {
    case WP_COLOR_MANAGER_V1_PRIMARIES_SRGB:
        creator->description.primaries = ColorPrimaries::srgb();
        creator->description.namedPrimaries = NamedPrimaries::Srgb;
        break;
    case WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3:
        creator->description.primaries = ColorPrimaries::displayP3();
        creator->description.namedPrimaries = NamedPrimaries::DisplayP3;
        break;
    case WP_COLOR_MANAGER_V1_PRIMARIES_BT2020:
        creator->description.primaries = ColorPrimaries::bt2020();
        creator->description.namedPrimaries = NamedPrimaries::Bt2020;
        break;
    default:
        wl_resource_post_error(
                resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_PRIMARIES_NAMED,
                "unsupported named primaries");
        return;
    }
    creator->hasPrimaries = true;
}

void paramsSetPrimaries(wl_client *, wl_resource *resource, int32_t rx, int32_t ry, int32_t gx,
                        int32_t gy, int32_t bx, int32_t by, int32_t wx, int32_t wy)
{
    auto *creator = getUserDataAs<ParamsCreator>(resource);
    if (creator->hasPrimaries) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "primaries were already set");
        return;
    }
    const auto decode = [](int32_t v) { return static_cast<float>(v / kPrimaryScale); };
    creator->description.primaries = {
            {decode(rx), decode(ry)},
            {decode(gx), decode(gy)},
            {decode(bx), decode(by)},
            {decode(wx), decode(wy)},
    };
    creator->description.namedPrimaries = NamedPrimaries::Custom;
    creator->hasPrimaries = true;
}

void paramsSetLuminances(wl_client *, wl_resource *resource, uint32_t, uint32_t, uint32_t)
{
    wl_resource_post_error(resource,
                           WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
                           "set_luminances is not supported");
}

void paramsUnsupportedMasteringPrimaries(wl_client *, wl_resource *resource, int32_t, int32_t,
                                         int32_t, int32_t, int32_t, int32_t, int32_t, int32_t)
{
    wl_resource_post_error(resource,
                           WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
                           "mastering display primaries are not supported");
}

void paramsUnsupportedMasteringLuminance(wl_client *, wl_resource *resource, uint32_t, uint32_t)
{
    wl_resource_post_error(resource,
                           WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
                           "mastering luminance is not supported");
}

void paramsSetMaxCll(wl_client *, wl_resource *resource, uint32_t maxCll)
{
    auto *creator = getUserDataAs<ParamsCreator>(resource);
    if (creator->maxCll) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "max_cll was already set");
        return;
    }
    creator->maxCll = maxCll;
}

void paramsSetMaxFall(wl_client *, wl_resource *resource, uint32_t maxFall)
{
    auto *creator = getUserDataAs<ParamsCreator>(resource);
    if (creator->maxFall) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "max_fall was already set");
        return;
    }
    creator->maxFall = maxFall;
}

const struct wp_image_description_creator_params_v1_interface paramsCreatorImplementation = {
        paramsCreate,
        paramsSetTfNamed,
        paramsSetTfPower,
        paramsSetPrimariesNamed,
        paramsSetPrimaries,
        paramsSetLuminances,
        paramsUnsupportedMasteringPrimaries,
        paramsUnsupportedMasteringLuminance,
        paramsSetMaxCll,
        paramsSetMaxFall,
};

// --- wp_color_manager_v1 ---

void managerGetOutput(wl_client *client, wl_resource *resource, uint32_t id,
                      wl_resource *outputResource)
{
    auto *binding = getUserDataAs<ManagerBinding>(resource);
    wl_resource *outRes = wl_resource_create(client, &wp_color_management_output_v1_interface,
                                             wl_resource_get_version(resource), id);
    if (!outRes) {
        wl_client_post_no_memory(client);
        return;
    }
    try {
        setImplementation(outRes, &outputImplementation,
                          std::make_unique<ColorManagementOutput>(
                                  binding->state, outputNameFromResource(outputResource),
                                  outputCaptureSource(outputResource), outRes));
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(outRes);
        wl_client_post_no_memory(client);
    }
}

void managerGetSurface(wl_client *client, wl_resource *resource, uint32_t id,
                       wl_resource *surfaceResource)
{
    auto *surface = getUserDataAs<Surface>(surfaceResource);
    if (surface->hasColorManagementSurface()) {
        wl_resource_post_error(resource, WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS,
                               "a color management surface already exists for that wl_surface");
        return;
    }
    wl_resource *surfRes = wl_resource_create(client, &wp_color_management_surface_v1_interface,
                                              wl_resource_get_version(resource), id);
    if (!surfRes) {
        wl_client_post_no_memory(client);
        return;
    }
    try {
        setImplementation(surfRes, &surfaceImplementation,
                          std::make_unique<ColorManagementSurface>(surface, surfRes));
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(surfRes);
        wl_client_post_no_memory(client);
    }
}

void managerGetSurfaceFeedback(wl_client *client, wl_resource *resource, uint32_t id,
                               wl_resource *surfaceResource)
{
    auto *binding = getUserDataAs<ManagerBinding>(resource);
    auto *surface = getUserDataAs<Surface>(surfaceResource);
    wl_resource *fbRes =
            wl_resource_create(client, &wp_color_management_surface_feedback_v1_interface,
                               wl_resource_get_version(resource), id);
    if (!fbRes) {
        wl_client_post_no_memory(client);
        return;
    }
    try {
        setImplementation(fbRes, &surfaceFeedbackImplementation,
                          std::make_unique<ColorManagementSurfaceFeedback>(binding->state, surface,
                                                                           fbRes));
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(fbRes);
        wl_client_post_no_memory(client);
    }
}

void managerCreateUnsupportedFeature(wl_client *, wl_resource *resource, uint32_t)
{
    wl_resource_post_error(resource, WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
                           "feature is not supported");
}

void managerCreateParametricCreator(wl_client *client, wl_resource *resource, uint32_t id)
{
    auto *binding = getUserDataAs<ManagerBinding>(resource);
    wl_resource *creatorRes =
            wl_resource_create(client, &wp_image_description_creator_params_v1_interface,
                               wl_resource_get_version(resource), id);
    if (!creatorRes) {
        wl_client_post_no_memory(client);
        return;
    }
    try {
        auto creator = std::make_unique<ParamsCreator>();
        creator->manager = binding->state;
        setImplementation(creatorRes, &paramsCreatorImplementation, std::move(creator));
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(creatorRes);
        wl_client_post_no_memory(client);
    }
}

// Omit trailing fields added in protocol v2+ so this builds against wayland-protocols >= 1.41.
const struct wp_color_manager_v1_interface managerImplementation = {
        destroyResource,
        managerGetOutput,
        managerGetSurface,
        managerGetSurfaceFeedback,
        managerCreateUnsupportedFeature,
        managerCreateParametricCreator,
        managerCreateUnsupportedFeature,
};

struct StateOwner {
    wl_listener displayDestroy {};
    std::shared_ptr<ManagerState> state;
};

void bind(wl_client *client, void *data, uint32_t version, uint32_t id)
{
    auto *owner = static_cast<StateOwner *>(data);
    wl_resource *resource = wl_resource_create(client, &wp_color_manager_v1_interface,
                                               std::min(version, kManagerVersion), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    try {
        setImplementation(resource, &managerImplementation,
                          std::make_unique<ManagerBinding>(ManagerBinding {owner->state}));
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(resource);
        wl_client_post_no_memory(client);
        return;
    }

    wp_color_manager_v1_send_supported_intent(resource, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_color_manager_v1_send_supported_intent(resource, WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE);

    wp_color_manager_v1_send_supported_feature(resource, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
    wp_color_manager_v1_send_supported_feature(resource, WP_COLOR_MANAGER_V1_FEATURE_SET_PRIMARIES);
    wp_color_manager_v1_send_supported_feature(resource, WP_COLOR_MANAGER_V1_FEATURE_SET_TF_POWER);

    wp_color_manager_v1_send_supported_tf_named(resource,
                                                WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
    wp_color_manager_v1_send_supported_tf_named(resource,
                                                WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR);
    wp_color_manager_v1_send_supported_tf_named(resource,
                                                WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);

    wp_color_manager_v1_send_supported_primaries_named(resource,
                                                       WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
    wp_color_manager_v1_send_supported_primaries_named(resource,
                                                       WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    wp_color_manager_v1_send_supported_primaries_named(resource,
                                                       WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3);

    wp_color_manager_v1_send_done(resource);
}

void onDisplayDestroy(wl_listener *listener, void *)
{
    StateOwner *owner = wl_container_of(listener, owner, displayDestroy);
    if (owner->state)
        owner->state->compositor = nullptr;
    delete owner;
}

} // namespace

wl_global *createColorManagerGlobal(wl_display *display, compositor::Compositor *compositor)
{
    auto *owner = new StateOwner;
    owner->state = std::make_shared<ManagerState>();
    owner->state->compositor = compositor;
    owner->displayDestroy.notify = onDisplayDestroy;
    wl_display_add_destroy_listener(display, &owner->displayDestroy);
    wl_global *global = wl_global_create(display, &wp_color_manager_v1_interface, kManagerVersion,
                                         owner, bind);
    if (!global) {
        wl_list_remove(&owner->displayDestroy.link);
        delete owner;
        return nullptr;
    }
    return global;
}

} // namespace cutefish::wayland
