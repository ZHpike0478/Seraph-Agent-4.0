#include "hermes/tool_registry.hpp"
#include "test_support.hpp"

#include <stdexcept>

namespace {

hermes::ToolDefinition definition(std::string name, bool approval = false) {
    return hermes::ToolDefinition{
        std::move(name),
        "test tool",
        "test:read",
        {"admin", "user"},
        approval,
        nlohmann::json{{"type", "object"}}};
}

hermes::ToolPrincipal principal() {
    return hermes::ToolPrincipal{"user-12", "user", {"test:read"}};
}

} // namespace

HERMES_TEST(tool_registry_filters_catalog_by_permission_and_role) {
    hermes::ToolRegistry registry;
    registry.register_tool(definition("safe.read"), [](const auto&, const auto&) {
        return nlohmann::json{{"ok", true}};
    });
    const auto available = registry.available_to(principal());
    HERMES_REQUIRE_EQ(available.size(), 1U);
    HERMES_REQUIRE_EQ(available[0].name, "safe.read");

    const hermes::ToolPrincipal no_permission{"user-13", "user", {}};
    HERMES_REQUIRE(registry.available_to(no_permission).empty());
    bool denied = false;
    try {
        static_cast<void>(registry.invoke(
            "safe.read", nlohmann::json::object(), no_permission, false));
    } catch (const hermes::ToolAccessDenied&) {
        denied = true;
    }
    HERMES_REQUIRE(denied);

    const hermes::ToolPrincipal wrong_role{"service-1", "service", {"test:read"}};
    HERMES_REQUIRE(registry.available_to(wrong_role).empty());
    bool role_denied = false;
    try {
        static_cast<void>(registry.invoke(
            "safe.read", nlohmann::json::object(), wrong_role, false));
    } catch (const hermes::ToolAccessDenied&) {
        role_denied = true;
    }
    HERMES_REQUIRE(role_denied);
}

HERMES_TEST(tool_registry_requires_explicit_approval_when_declared) {
    hermes::ToolRegistry registry;
    registry.register_tool(definition("future.write", true), [](const auto&, const auto&) {
        return nlohmann::json{{"changed", true}};
    });
    bool approval_required = false;
    try {
        static_cast<void>(registry.invoke(
            "future.write", nlohmann::json::object(), principal(), false));
    } catch (const hermes::ToolApprovalRequired&) {
        approval_required = true;
    }
    HERMES_REQUIRE(approval_required);
    HERMES_REQUIRE(registry.invoke(
        "future.write", nlohmann::json::object(), principal(), true)["changed"]);
}

HERMES_TEST(tool_registry_rejects_duplicate_and_invalid_definitions) {
    hermes::ToolRegistry registry;
    bool invalid_rejected = false;
    try {
        registry.register_tool(definition("../unsafe"), [](const auto&, const auto&) {
            return nlohmann::json::object();
        });
    } catch (const std::invalid_argument&) {
        invalid_rejected = true;
    }
    HERMES_REQUIRE(invalid_rejected);

    registry.register_tool(definition("safe.read"), [](const auto&, const auto&) {
        return nlohmann::json::object();
    });
    bool duplicate_rejected = false;
    try {
        registry.register_tool(definition("safe.read"), [](const auto&, const auto&) {
            return nlohmann::json::object();
        });
    } catch (const std::invalid_argument&) {
        duplicate_rejected = true;
    }
    HERMES_REQUIRE(duplicate_rejected);
}

HERMES_TEST(tool_registry_requires_object_arguments_and_known_tools) {
    hermes::ToolRegistry registry;
    registry.register_tool(definition("safe.read"), [](const auto&, const auto&) {
        return nlohmann::json::object();
    });
    bool shape_rejected = false;
    try {
        static_cast<void>(registry.invoke(
            "safe.read", nlohmann::json::array(), principal(), false));
    } catch (const std::invalid_argument&) {
        shape_rejected = true;
    }
    HERMES_REQUIRE(shape_rejected);

    bool unknown_rejected = false;
    try {
        static_cast<void>(registry.invoke(
            "missing.tool", nlohmann::json::object(), principal(), false));
    } catch (const std::invalid_argument&) {
        unknown_rejected = true;
    }
    HERMES_REQUIRE(unknown_rejected);
}
