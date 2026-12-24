#include "skui_internal.h"

#include "perf_trace.h"
#include "skui_media_controller.h"
#include "skui_runtime_helpers.h"

#include "include/core/SkCanvas.h"
#include "include/core/SkColorType.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPaint.h"
#include "include/core/SkSurface.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace skui {
namespace {

const std::string& selectableTextValue(const Node& node);

void rebindParents(Node& node, Node* parent) {
    node.parent = parent;
    for (auto& child : node.children) {
        rebindParents(*child, &node);
    }
}

size_t countDomNodes(const Node& node) {
    size_t count = 1;
    for (const auto& child : node.children) {
        count += countDomNodes(*child);
    }
    return count;
}

std::string formatMemoryBytes(size_t bytes) {
    constexpr size_t kKibibyte = 1024u;
    constexpr size_t kMebibyte = 1024u * 1024u;
    std::ostringstream output;
    if (bytes >= kMebibyte) {
        output << std::fixed << std::setprecision(1)
               << static_cast<double>(bytes) / static_cast<double>(kMebibyte)
               << " MiB";
    } else if (bytes >= kKibibyte) {
        output << std::fixed << std::setprecision(1)
               << static_cast<double>(bytes) / static_cast<double>(kKibibyte)
               << " KiB";
    } else {
        output << bytes << " B";
    }
    return output.str();
}

bool isRenderableNode(const Node& node) {
    return node.style.display != Display::None &&
           node.style.visibility != Visibility::Hidden &&
           node.layout.w > 0.0f &&
           node.layout.h > 0.0f;
}

bool clipsHitTestChildren(const Node& node) {
    return node.style.overflowX != Overflow::Visible ||
           node.style.overflowY != Overflow::Visible ||
           node.scrollX > 0.0f ||
           node.scrollY > 0.0f;
}

LayoutTransform multiplyTransform(const LayoutTransform& lhs,
                                  const LayoutTransform& rhs) {
    return {
        lhs.m11 * rhs.m11 + lhs.m21 * rhs.m12,
        lhs.m12 * rhs.m11 + lhs.m22 * rhs.m12,
        lhs.m11 * rhs.m21 + lhs.m21 * rhs.m22,
        lhs.m12 * rhs.m21 + lhs.m22 * rhs.m22,
        lhs.m11 * rhs.translationX + lhs.m21 * rhs.translationY +
            lhs.translationX,
        lhs.m12 * rhs.translationX + lhs.m22 * rhs.translationY +
            lhs.translationY,
    };
}

LayoutTransform translationTransform(float x, float y) {
    LayoutTransform transform;
    transform.translationX = x;
    transform.translationY = y;
    return transform;
}

float resolveTransformLength(const Length& length, float reference) {
    if (length.unit == LengthUnit::Percent) {
        return reference * length.value * 0.01f;
    }
    return length.unit == LengthUnit::Auto ? 0.0f : length.value;
}

LayoutTransform operationTransform(const TransformOperation& operation,
                                   const Rect& layout) {
    if (operation.kind == TransformOperationKind::Translate) {
        return translationTransform(
            resolveTransformLength(operation.translateX, layout.w),
            resolveTransformLength(operation.translateY, layout.h));
    }
    if (operation.kind == TransformOperationKind::Scale) {
        LayoutTransform transform;
        transform.m11 = operation.scaleX;
        transform.m22 = operation.scaleY;
        return transform;
    }

    constexpr float kDegreesToRadians = 3.14159265358979323846f / 180.0f;
    const float radians = operation.rotateDeg * kDegreesToRadians;
    const float cosine = std::cos(radians);
    const float sine = std::sin(radians);
    LayoutTransform transform;
    transform.m11 = cosine;
    transform.m12 = sine;
    transform.m21 = -sine;
    transform.m22 = cosine;
    return transform;
}

LayoutTransform nodeTransform(const Node& node) {
    if (node.style.transform.isIdentity()) {
        return {};
    }

    const float originX = node.layout.x +
        resolveTransformLength(node.style.transformOrigin.x, node.layout.w);
    const float originY = node.layout.y +
        resolveTransformLength(node.style.transformOrigin.y, node.layout.h);
    LayoutTransform transform = translationTransform(originX, originY);
    for (const TransformOperation& operation : node.style.transform.operations) {
        transform = multiplyTransform(
            transform, operationTransform(operation, node.layout));
    }
    return multiplyTransform(
        transform, translationTransform(-originX, -originY));
}

bool inverseTransformPoint(const LayoutTransform& transform,
                           float x,
                           float y,
                           float& mappedX,
                           float& mappedY) {
    const float determinant = transform.m11 * transform.m22 -
                              transform.m12 * transform.m21;
    if (std::abs(determinant) <= 0.000001f) {
        return false;
    }

    const float translatedX = x - transform.translationX;
    const float translatedY = y - transform.translationY;
    mappedX = (transform.m22 * translatedX -
               transform.m21 * translatedY) / determinant;
    mappedY = (-transform.m12 * translatedX +
               transform.m11 * translatedY) / determinant;
    return true;
}

LayoutRect transformedBounds(const Rect& rect,
                             const LayoutTransform& transform) {
    const auto transformPoint = [&transform](float x, float y) {
        return std::pair{
            transform.m11 * x + transform.m21 * y + transform.translationX,
            transform.m12 * x + transform.m22 * y + transform.translationY,
        };
    };
    const auto topLeft = transformPoint(rect.x, rect.y);
    const auto topRight = transformPoint(rect.x + rect.w, rect.y);
    const auto bottomLeft = transformPoint(rect.x, rect.y + rect.h);
    const auto bottomRight = transformPoint(rect.x + rect.w, rect.y + rect.h);
    const float left = std::min({
        topLeft.first, topRight.first, bottomLeft.first, bottomRight.first});
    const float top = std::min({
        topLeft.second, topRight.second, bottomLeft.second, bottomRight.second});
    const float right = std::max({
        topLeft.first, topRight.first, bottomLeft.first, bottomRight.first});
    const float bottom = std::max({
        topLeft.second, topRight.second, bottomLeft.second, bottomRight.second});
    return {left, top, right - left, bottom - top};
}

std::optional<LayoutRect> intersectClip(
    const std::optional<LayoutRect>& current,
    const LayoutRect& next) {
    if (!current) {
        return next;
    }
    const float left = std::max(current->x, next.x);
    const float top = std::max(current->y, next.y);
    const float right = std::min(
        current->x + current->width, next.x + next.width);
    const float bottom = std::min(
        current->y + current->height, next.y + next.height);
    return LayoutRect{
        left,
        top,
        std::max(0.0f, right - left),
        std::max(0.0f, bottom - top),
    };
}

bool intersectsClip(const LayoutRect& bounds,
                    const std::optional<LayoutRect>& clip) {
    if (!clip) {
        return true;
    }
    return bounds.x < clip->x + clip->width &&
           bounds.x + bounds.width > clip->x &&
           bounds.y < clip->y + clip->height &&
           bounds.y + bounds.height > clip->y;
}

bool usesIntrinsicDimension(const std::optional<Length>& dimension) {
    return !dimension || dimension->unit == LengthUnit::Auto;
}

void expandIntrinsicContentSize(const Node& node,
                                const Rect& rootLayout,
                                LayoutSize& contentSize) {
    if (node.style.display == Display::None) {
        return;
    }

    float width = node.layout.w;
    float height = node.layout.h;
    const bool usesIntrinsicWidth = usesIntrinsicDimension(node.style.width);
    const bool usesIntrinsicHeight = usesIntrinsicDimension(node.style.height);
    if (usesIntrinsicWidth && usesIntrinsicHeight) {
        width = std::max(width, node.intrinsicWidth);
        height = std::max(height, node.intrinsicHeight);
    }
    if (node.tag != "html" && node.tag != "body") {
        contentSize.width = std::max(
            contentSize.width, node.layout.x - rootLayout.x + width);
        contentSize.height = std::max(
            contentSize.height, node.layout.y - rootLayout.y + height);
    }
    for (const auto& child : node.children) {
        expandIntrinsicContentSize(*child, rootLayout, contentSize);
    }
}

std::string resolveLayoutPageSource(const Document& document,
                                    std::string_view source) {
    std::filesystem::path path = pathFromUtf8(source);
    if (!path.is_absolute() && !document.basePath.empty()) {
        path = pathFromUtf8(document.basePath) / path;
    }
    return pathToUtf8(path.lexically_normal());
}

struct LayoutSnapshotTraversal {
    LayoutTransform transform;
    std::optional<LayoutRect> clipRect;
    float opacity = 1.0f;
};

void collectLayoutPageSnapshots(
    const Document& document,
    const Node& node,
    const LayoutSnapshotTraversal& parent,
    std::vector<LayoutPageSnapshot>& snapshots) {
    if (node.style.display == Display::None) {
        return;
    }

    LayoutTransform transform = parent.transform;
    const float stickyOffsetY = stickyVisualOffsetY(node);
    if (stickyOffsetY != 0.0f) {
        transform = multiplyTransform(
            transform, translationTransform(0.0f, stickyOffsetY));
    }
    transform = multiplyTransform(transform, nodeTransform(node));
    const float opacity = parent.opacity *
        clampf(node.style.opacity, 0.0f, 1.0f);

    if (node.tag == "skui-page") {
        LayoutPageSnapshot snapshot;
        snapshot.id = node.id;
        snapshot.source = node.src;
        snapshot.resolvedSource = resolveLayoutPageSource(document, node.src);
        snapshot.rect = {
            node.layout.x,
            node.layout.y,
            node.layout.w,
            node.layout.h,
        };
        snapshot.transform = transform;
        snapshot.clipRect = parent.clipRect;
        snapshot.opacity = opacity;
        snapshot.zIndex = node.style.zIndex;
        snapshot.paintOrder = snapshots.size();
        const LayoutRect visualBounds = transformedBounds(node.layout, transform);
        snapshot.visible = node.style.visibility == Visibility::Visible &&
                           opacity > 0.0f &&
                           node.layout.w > 0.0f &&
                           node.layout.h > 0.0f &&
                           intersectsClip(visualBounds, parent.clipRect);
        snapshot.hitTestable = snapshot.visible &&
                               node.style.pointerEvents != PointerEvents::None;
        snapshot.usesIntrinsicWidth = usesIntrinsicDimension(node.style.width);
        snapshot.usesIntrinsicHeight = usesIntrinsicDimension(node.style.height);
        snapshots.push_back(std::move(snapshot));
    }

    LayoutSnapshotTraversal childTraversal;
    childTraversal.transform = transform;
    childTraversal.clipRect = parent.clipRect;
    childTraversal.opacity = opacity;
    const bool clipsChildren = node.style.overflowX != Overflow::Visible ||
                               node.style.overflowY != Overflow::Visible ||
                               node.scrollX > 0.0f ||
                               node.scrollY > 0.0f;
    if (clipsChildren) {
        childTraversal.clipRect = intersectClip(
            childTraversal.clipRect,
            transformedBounds(scrollContentClipRect(node), transform));
        childTraversal.transform = multiplyTransform(
            childTraversal.transform,
            translationTransform(-node.scrollX, -node.scrollY));
    }

    if (requiresZIndexOrdering(node)) {
        const std::vector<const Node*> orderedChildren =
            childrenInPaintOrder(node);
        for (const Node* child : orderedChildren) {
            collectLayoutPageSnapshots(
                document, *child, childTraversal, snapshots);
        }
    } else {
        for (const auto& child : node.children) {
            collectLayoutPageSnapshots(
                document, *child, childTraversal, snapshots);
        }
    }
}

Node* hitTest(Node& node, float x, float y) {
    const float stickyOffsetY = stickyVisualOffsetY(node);
    float localX = x;
    float localY = y - stickyOffsetY;
    if (!node.style.transform.isIdentity() &&
        !inverseTransformPoint(
            nodeTransform(node), localX, localY, localX, localY)) {
        return nullptr;
    }
    if (!isRenderableNode(node)) {
        return nullptr;
    }
    const bool insideLayout = node.layout.contains(localX, localY);
    if (!insideLayout && clipsHitTestChildren(node)) {
        return nullptr;
    }
    const Rect contentClip = scrollContentClipRect(node);
    if (!contentClip.contains(localX, localY) &&
        (node.style.scrollbarGutterStable || shouldShowScrollbarX(node) || shouldShowScrollbarY(node))) {
        return insideLayout && node.style.pointerEvents != PointerEvents::None ? &node : nullptr;
    }
    const float childX = localX + node.scrollX;
    const float childY = localY + node.scrollY;
    if (requiresZIndexOrdering(node)) {
        const std::vector<Node*> orderedChildren = childrenInPaintOrder(node);
        for (auto it = orderedChildren.rbegin(); it != orderedChildren.rend(); ++it) {
            if (Node* hit = hitTest(**it, childX, childY)) {
                return hit;
            }
        }
    } else {
        for (auto it = node.children.rbegin(); it != node.children.rend(); ++it) {
            if (Node* hit = hitTest(**it, childX, childY)) {
                return hit;
            }
        }
    }
    return insideLayout && node.style.pointerEvents != PointerEvents::None ? &node : nullptr;
}

void collectChain(Node* node, std::vector<Node*>& out) {
    out.clear();
    for (Node* current = node; current; current = current->parent) {
        out.push_back(current);
    }
}

bool containsNode(const std::vector<Node*>& nodes, const Node& node) {
    return std::find(nodes.begin(), nodes.end(), &node) != nodes.end();
}

bool isNodeDisabled(const Node& node) {
    return node.attributes.contains("disabled");
}

Node* disabledTarget(Node* leaf) {
    for (Node* current = leaf; current; current = current->parent) {
        if (isNodeDisabled(*current)) {
            return current;
        }
    }
    return nullptr;
}

bool hasClass(const Node& node, std::string_view className) {
    return std::find(node.classes.begin(), node.classes.end(), className) != node.classes.end();
}

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

bool isSingleClipboardUrl(std::string_view text) {
    const std::string value = trim(text);
    if (value.empty()) {
        return false;
    }
    const std::string lower = lowerAscii(value);
    if (!lower.starts_with("http://") &&
        !lower.starts_with("https://")) {
        return false;
    }
    return std::none_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isspace(ch) != 0;
    });
}

bool clipboardItemsAreTextOnly(const std::vector<ClipboardItem>& items) {
    return std::all_of(items.begin(), items.end(), [](const ClipboardItem& item) {
        return item.type == ClipboardItemType::Text;
    });
}

std::string clipboardTextFromItems(const std::vector<ClipboardItem>& items) {
    std::string text;
    for (const ClipboardItem& item : items) {
        text += item.text;
    }
    return text;
}

bool shouldPreferPlainClipboardUrl(const ClipboardContent& content) {
    if (!isSingleClipboardUrl(content.text) ||
        content.items.empty() ||
        !clipboardItemsAreTextOnly(content.items)) {
        return false;
    }

    return trim(clipboardTextFromItems(content.items)) != trim(content.text);
}

std::string classAttributeValue(const std::vector<std::string>& classes) {
    std::string value;
    for (const std::string& className : classes) {
        if (!value.empty()) {
            value.push_back(' ');
        }
        value += className;
    }
    return value;
}

std::string escapeClipboardHtml(std::string_view value) {
    std::string escaped;
    escaped.reserve(value.size());
    for (const char character : value) {
        switch (character) {
        case '&':
            escaped += "&amp;";
            break;
        case '<':
            escaped += "&lt;";
            break;
        case '>':
            escaped += "&gt;";
            break;
        case '"':
            escaped += "&quot;";
            break;
        default:
            escaped.push_back(character);
            break;
        }
    }
    return escaped;
}

bool isUriUnreserved(unsigned char character) {
    return std::isalnum(character) != 0 || character == '-' ||
           character == '.' || character == '_' || character == '~';
}

std::string clipboardSourceUrl(std::string_view source) {
    if (source.find("://") != std::string_view::npos ||
        source.starts_with("data:") || source.starts_with("file:")) {
        return std::string(source);
    }

    constexpr char kHexDigits[] = "0123456789ABCDEF";
    std::string url = "file:///";
    url.reserve(url.size() + source.size());
    for (unsigned char character : source) {
        if (character == '\\') {
            url.push_back('/');
        } else if (isUriUnreserved(character) || character == '/' ||
                   character == ':') {
            url.push_back(static_cast<char>(character));
        } else {
            url.push_back('%');
            url.push_back(kHexDigits[character >> 4u]);
            url.push_back(kHexDigits[character & 0x0Fu]);
        }
    }
    return url;
}

std::optional<ClipboardItem> clipboardItemFromAtomicNode(const Node& node) {
    const auto kind = node.attributes.find("data-clipboard-kind");
    const auto source = node.attributes.find("data-clipboard-path");
    if (kind != node.attributes.end() && source != node.attributes.end() &&
        !source->second.empty()) {
        const auto name = node.attributes.find("data-clipboard-name");
        const ClipboardItemType type = lowerAscii(kind->second) == "image"
            ? ClipboardItemType::Image
            : ClipboardItemType::File;
        return ClipboardItem{
            type,
            name == node.attributes.end() ? std::string{} : name->second,
            source->second,
        };
    }

    if (node.tag == "img" && !node.src.empty()) {
        const auto alternative = node.attributes.find("alt");
        return ClipboardItem{
            ClipboardItemType::Image,
            alternative == node.attributes.end()
                ? std::string{}
                : alternative->second,
            node.src,
        };
    }
    if (node.tag == "a") {
        const auto sourceAttribute = node.attributes.find("href");
        if (sourceAttribute != node.attributes.end() &&
            !sourceAttribute->second.empty()) {
            const auto download = node.attributes.find("download");
            return ClipboardItem{
                ClipboardItemType::File,
                download == node.attributes.end()
                    ? textContent(node)
                    : download->second,
                sourceAttribute->second,
            };
        }
    }
    for (const std::unique_ptr<Node>& child : node.children) {
        if (std::optional<ClipboardItem> item =
                clipboardItemFromAtomicNode(*child)) {
            return item;
        }
    }
    return std::nullopt;
}

void appendClipboardItem(ClipboardContent& content, ClipboardItem item) {
    if (item.type == ClipboardItemType::Text && item.text.empty()) {
        return;
    }
    if (item.type == ClipboardItemType::Text && !content.items.empty() &&
        content.items.back().type == ClipboardItemType::Text) {
        content.items.back().text += item.text;
    } else {
        content.items.push_back(item);
    }

    if (item.type == ClipboardItemType::Text) {
        content.text += item.text;
        const std::string escaped = escapeClipboardHtml(item.text);
        for (size_t index = 0; index < escaped.size(); ++index) {
            if (escaped[index] == '\n') {
                content.html += "<br>";
            } else if (escaped[index] != '\r') {
                content.html.push_back(escaped[index]);
            }
        }
        return;
    }

    const std::string sourceUrl = clipboardSourceUrl(item.source);
    if (item.type == ClipboardItemType::Image) {
        content.html += "<img src=\"";
        content.html += escapeClipboardHtml(sourceUrl);
        content.html += "\" alt=\"";
        content.html += escapeClipboardHtml(item.text);
        content.html += "\">";
    } else {
        content.html += "<a href=\"";
        content.html += escapeClipboardHtml(sourceUrl);
        content.html += "\" download=\"";
        content.html += escapeClipboardHtml(item.text);
        content.html += "\">";
        content.html += escapeClipboardHtml(item.text);
        content.html += "</a>";
    }
    content.text += item.text;
    if (!item.source.empty() &&
        item.source.find("://") == std::string::npos &&
        !item.source.starts_with("data:") &&
        !item.source.starts_with("file:")) {
        content.filePaths.push_back(item.source);
    }
}

Node* findById(Node& node, std::string_view id) {
    if (node.id == id) {
        return &node;
    }
    for (auto& child : node.children) {
        if (Node* found = findById(*child, id)) {
            return found;
        }
    }
    return nullptr;
}

const Node* findById(const Node& node, std::string_view id) {
    if (node.id == id) {
        return &node;
    }
    for (const auto& child : node.children) {
        if (const Node* found = findById(*child, id)) {
            return found;
        }
    }
    return nullptr;
}

bool hasConflictingLayoutPageId(const Node& node, const Node& documentRoot) {
    if (node.tag == "skui-page" && findById(documentRoot, node.id)) {
        return true;
    }
    for (const auto& child : node.children) {
        if (hasConflictingLayoutPageId(*child, documentRoot)) {
            return true;
        }
    }
    return false;
}

bool containsNode(const Node& root, const Node* node) {
    if (!node) {
        return false;
    }
    if (&root == node) {
        return true;
    }
    for (const auto& child : root.children) {
        if (containsNode(*child, node)) {
            return true;
        }
    }
    return false;
}

std::optional<size_t> childIndex(Node& parent, const Node& child) {
    for (size_t i = 0; i < parent.children.size(); ++i) {
        if (parent.children[i].get() == &child) {
            return i;
        }
    }
    return std::nullopt;
}

bool updateStateTree(Node& node,
                     const std::vector<Node*>& hovered,
                     const std::vector<Node*>& active,
                     bool ancestorDisabled = false) {
    bool changed = false;
    const bool disabled = ancestorDisabled || isNodeDisabled(node);
    const bool nextHovered = !disabled && containsNode(hovered, node);
    const bool nextActive = !disabled && containsNode(active, node);
    if (node.hovered != nextHovered) {
        node.hovered = nextHovered;
        changed = true;
    }
    if (node.active != nextActive) {
        node.active = nextActive;
        changed = true;
    }
    for (auto& child : node.children) {
        changed = updateStateTree(*child, hovered, active, disabled) || changed;
    }
    return changed;
}

bool isPointerEvent(EventType type) {
    return type == EventType::MouseMove ||
           type == EventType::MouseLeave ||
           type == EventType::MouseDown ||
           type == EventType::MouseUp ||
           type == EventType::MouseDoubleClick ||
           type == EventType::MouseWheel;
}

bool isEditableNode(const Node* node) {
    return node && isTextEditingNode(*node);
}

bool isSelectableTextNode(const Node* node) {
    return node && node->tag == "selectable";
}

bool isTextareaNode(const Node* node) {
    return node && node->tag == "textarea";
}

bool isReadOnlyContentEditable(const Node* node) {
    const Node* host = contentEditableEditingHost(node);
    if (!host) {
        return false;
    }
    const auto readOnly = host->attributes.find("aria-readonly");
    return readOnly != host->attributes.end() &&
           lowerAscii(trim(readOnly->second)) == "true";
}

Node* inputTarget(Node* leaf) {
    if (disabledTarget(leaf)) {
        return nullptr;
    }
    for (Node* current = leaf; current; current = current->parent) {
        if (isEditableNode(current)) {
            return current;
        }
        if (contentEditableState(*current) == ContentEditableState::False) {
            return nullptr;
        }
    }
    return nullptr;
}

Node* contentEditableAtomicTarget(Node* leaf) {
    Node* atomic = nullptr;
    for (Node* current = leaf; current; current = current->parent) {
        if (contentEditableState(*current) ==
            ContentEditableState::False) {
            atomic = current;
        }
        if (isContentEditableEditingHost(*current)) {
            return atomic;
        }
    }
    return nullptr;
}

Node* contentEditableHostAround(Node* leaf) {
    for (Node* current = leaf; current; current = current->parent) {
        if (isContentEditableEditingHost(*current)) {
            return current;
        }
    }
    return nullptr;
}

Node* inputEventTarget(Node& node) {
    if (Node* host = contentEditableEditingHost(&node)) {
        return host;
    }
    return &node;
}

Node* selectableTextTarget(Node* leaf) {
    if (disabledTarget(leaf)) {
        return nullptr;
    }
    for (Node* current = leaf; current; current = current->parent) {
        if (isSelectableTextNode(current)) {
            return current;
        }
    }
    return nullptr;
}

Node* checkableTarget(Node* leaf) {
    if (disabledTarget(leaf)) {
        return nullptr;
    }
    for (Node* current = leaf; current; current = current->parent) {
        if (isCheckableNode(*current)) {
            return current;
        }
    }
    return nullptr;
}

Node* firstCheckableDescendant(Node& node) {
    if (isCheckableNode(node) && !isNodeDisabled(node)) {
        return &node;
    }
    for (auto& child : node.children) {
        if (Node* checkable = firstCheckableDescendant(*child)) {
            return checkable;
        }
    }
    return nullptr;
}

Node* associatedCheckableTarget(Node* leaf, Node& root) {
    if (Node* checkable = checkableTarget(leaf)) {
        return checkable;
    }
    for (Node* current = leaf; current; current = current->parent) {
        if (current->tag != "label") {
            continue;
        }
        const auto controlId = current->attributes.find("for");
        if (controlId != current->attributes.end() &&
            !controlId->second.empty()) {
            Node* control = findById(root, controlId->second);
            return control && isCheckableNode(*control) &&
                           !isNodeDisabled(*control)
                ? control
                : nullptr;
        }
        return firstCheckableDescendant(*current);
    }
    return nullptr;
}

Node* selectTarget(Node* leaf) {
    if (disabledTarget(leaf)) {
        return nullptr;
    }
    for (Node* current = leaf; current; current = current->parent) {
        if (isSelectNode(*current)) {
            return current;
        }
    }
    return nullptr;
}

Node* optionTarget(Node* leaf) {
    for (Node* current = leaf; current; current = current->parent) {
        if (isOptionNode(*current)) {
            return current;
        }
        if (isSelectNode(*current)) {
            return nullptr;
        }
    }
    return nullptr;
}

Node* actionTarget(Node* leaf) {
    if (disabledTarget(leaf)) {
        return nullptr;
    }
    for (Node* current = leaf; current; current = current->parent) {
        if (!current->action.empty()) {
            return current;
        }
    }
    return nullptr;
}

Node* mouseEventTarget(Node* leaf) {
    if (disabledTarget(leaf)) {
        return nullptr;
    }
    if (Node* target = actionTarget(leaf)) {
        return target;
    }
    if (Node* target = inputTarget(leaf)) {
        return target;
    }
    if (Node* target = checkableTarget(leaf)) {
        return target;
    }
    if (Node* target = selectTarget(leaf)) {
        return target;
    }
    if (Node* target = selectableTextTarget(leaf)) {
        return target;
    }
    return leaf;
}

bool isPointerConsumingTarget(Node* leaf) {
    return disabledTarget(leaf) ||
           actionTarget(leaf) ||
           inputTarget(leaf) ||
           checkableTarget(leaf) ||
           selectTarget(leaf) ||
           optionTarget(leaf) ||
           selectableTextTarget(leaf);
}

const Node::TextLink* selectableLinkAtIndex(const Node& node, size_t index) {
    if (!isSelectableTextNode(&node)) {
        return nullptr;
    }
    for (const Node::TextLink& link : node.textLinks) {
        if (index >= link.start && index < link.end && !link.action.empty()) {
            return &link;
        }
    }
    return nullptr;
}

std::optional<Cursor> explicitCursorForNode(Node* leaf) {
    for (Node* current = leaf; current; current = current->parent) {
        if (current->style.cursor != Cursor::Auto) {
            return current->style.cursor;
        }
    }
    return std::nullopt;
}

Cursor defaultCursorForNode(Node* leaf) {
    if (inputTarget(leaf) || selectableTextTarget(leaf)) {
        return Cursor::Text;
    }
    return Cursor::Default;
}

Cursor cursorForNode(Node* leaf) {
    if (const std::optional<Cursor> cursor = explicitCursorForNode(leaf)) {
        return *cursor;
    }
    return defaultCursorForNode(leaf);
}

bool canScrollX(const Node& node) {
    return shouldShowScrollbarX(node) && scrollMaxX(node) > 0.0f;
}

bool canScrollY(const Node& node) {
    return shouldShowScrollbarY(node) && scrollMaxY(node) > 0.0f;
}

bool allowsProgrammaticScrollX(const Node& node) {
    return node.tag == "textarea" ||
           node.style.overflowX == Overflow::Auto ||
           node.style.overflowX == Overflow::Scroll;
}

bool allowsProgrammaticScrollY(const Node& node) {
    return node.tag == "textarea" ||
           node.style.overflowY == Overflow::Auto ||
           node.style.overflowY == Overflow::Scroll;
}

bool isProgrammaticScrollContainer(const Node& node) {
    return allowsProgrammaticScrollX(node) || allowsProgrammaticScrollY(node);
}

ScrollState scrollStateForNode(const Node& node) {
    return {
        node.scrollX,
        node.scrollY,
        scrollMaxX(node),
        scrollMaxY(node),
        scrollViewportWidth(node),
        scrollViewportHeight(node),
        node.scrollContentWidth,
        node.scrollContentHeight,
    };
}

bool setNodeScrollOffset(Node& node, float scrollX, float scrollY) {
    const float nextX = allowsProgrammaticScrollX(node)
                            ? clampf(scrollX, 0.0f, scrollMaxX(node))
                            : node.scrollX;
    const float nextY = allowsProgrammaticScrollY(node)
                            ? clampf(scrollY, 0.0f, scrollMaxY(node))
                            : node.scrollY;
    const bool changed = nextX != node.scrollX || nextY != node.scrollY;
    node.scrollX = nextX;
    node.scrollY = nextY;
    return changed;
}

float nearestVisibilityDelta(float start,
                             float end,
                             float viewportStart,
                             float viewportEnd) {
    const bool before = start < viewportStart;
    const bool after = end > viewportEnd;
    if (before == after) {
        return 0.0f;
    }
    return before ? start - viewportStart : end - viewportEnd;
}

enum class ScrollbarAxis {
    None,
    Horizontal,
    Vertical
};

struct ScrollbarGeometry {
    float trackStart = 0.0f;
    float trackCross = 0.0f;
    float trackLength = 0.0f;
    float thumbStart = 0.0f;
    float thumbLength = 0.0f;
    float maxScroll = 0.0f;
};

struct ScrollbarHit {
    Node* node = nullptr;
    ScrollbarAxis axis = ScrollbarAxis::None;
    float dragOffset = 0.0f;
};

bool wantsScrollbarX(const Node& node) {
    return shouldShowScrollbarX(node);
}

bool wantsScrollbarY(const Node& node) {
    return shouldShowScrollbarY(node);
}

std::optional<ScrollbarGeometry> scrollbarGeometry(const Node& node, ScrollbarAxis axis) {
    if (node.layout.w <= 0.0f || node.layout.h <= 0.0f) {
        return std::nullopt;
    }

    const bool showX = wantsScrollbarX(node);
    const bool showY = wantsScrollbarY(node);
    if ((axis == ScrollbarAxis::Horizontal && !showX) || (axis == ScrollbarAxis::Vertical && !showY)) {
        return std::nullopt;
    }

    ScrollbarGeometry geometry;
    if (axis == ScrollbarAxis::Vertical) {
        geometry.maxScroll = scrollMaxY(node);
        geometry.trackStart = node.layout.y + kSkuiScrollbarInset;
        geometry.trackCross = node.layout.x + node.layout.w - kSkuiScrollbarInset - kSkuiScrollbarThickness;
        geometry.trackLength = node.layout.h - kSkuiScrollbarInset * 2.0f - (showX ? kSkuiScrollbarThickness + kSkuiScrollbarInset : 0.0f);
        const float viewportHeight = scrollViewportHeight(node);
        const float ratio = node.scrollContentHeight <= 0.0f ? 1.0f : viewportHeight / node.scrollContentHeight;
        geometry.thumbLength = clampf(geometry.trackLength * ratio,
                                      std::min(kSkuiScrollbarMinThumb, geometry.trackLength),
                                      geometry.trackLength);
        const float travel = std::max(0.0f, geometry.trackLength - geometry.thumbLength);
        geometry.thumbStart = geometry.trackStart + (geometry.maxScroll <= 0.0f ? 0.0f : node.scrollY / geometry.maxScroll * travel);
    } else {
        geometry.maxScroll = scrollMaxX(node);
        geometry.trackStart = node.layout.x + kSkuiScrollbarInset;
        geometry.trackCross = node.layout.y + node.layout.h - kSkuiScrollbarInset - kSkuiScrollbarThickness;
        geometry.trackLength = node.layout.w - kSkuiScrollbarInset * 2.0f - (showY ? kSkuiScrollbarThickness + kSkuiScrollbarInset : 0.0f);
        const float viewportWidth = scrollViewportWidth(node);
        const float ratio = node.scrollContentWidth <= 0.0f ? 1.0f : viewportWidth / node.scrollContentWidth;
        geometry.thumbLength = clampf(geometry.trackLength * ratio,
                                      std::min(kSkuiScrollbarMinThumb, geometry.trackLength),
                                      geometry.trackLength);
        const float travel = std::max(0.0f, geometry.trackLength - geometry.thumbLength);
        geometry.thumbStart = geometry.trackStart + (geometry.maxScroll <= 0.0f ? 0.0f : node.scrollX / geometry.maxScroll * travel);
    }

    if (geometry.trackLength <= 0.0f || geometry.thumbLength <= 0.0f) {
        return std::nullopt;
    }
    return geometry;
}

std::optional<ScrollbarHit> scrollbarHitSelf(Node& node, float x, float y) {
    if (std::optional<ScrollbarGeometry> vertical = scrollbarGeometry(node, ScrollbarAxis::Vertical)) {
        const bool inTrack = x >= vertical->trackCross &&
                             x <= vertical->trackCross + kSkuiScrollbarThickness &&
                             y >= vertical->trackStart &&
                             y <= vertical->trackStart + vertical->trackLength;
        if (inTrack) {
            const bool inThumb = y >= vertical->thumbStart && y <= vertical->thumbStart + vertical->thumbLength;
            return ScrollbarHit{&node, ScrollbarAxis::Vertical, inThumb ? y - vertical->thumbStart : vertical->thumbLength * 0.5f};
        }
    }

    if (std::optional<ScrollbarGeometry> horizontal = scrollbarGeometry(node, ScrollbarAxis::Horizontal)) {
        const bool inTrack = x >= horizontal->trackStart &&
                             x <= horizontal->trackStart + horizontal->trackLength &&
                             y >= horizontal->trackCross &&
                             y <= horizontal->trackCross + kSkuiScrollbarThickness;
        if (inTrack) {
            const bool inThumb = x >= horizontal->thumbStart && x <= horizontal->thumbStart + horizontal->thumbLength;
            return ScrollbarHit{&node, ScrollbarAxis::Horizontal, inThumb ? x - horizontal->thumbStart : horizontal->thumbLength * 0.5f};
        }
    }

    return std::nullopt;
}

std::optional<ScrollbarHit> scrollbarHitTest(Node& node, float x, float y) {
    if (!isRenderableNode(node) || !node.layout.contains(x, y)) {
        return std::nullopt;
    }
    if (std::optional<ScrollbarHit> hit = scrollbarHitSelf(node, x, y)) {
        return hit;
    }
    const Rect contentClip = scrollContentClipRect(node);
    if (!contentClip.contains(x, y) &&
        (node.style.scrollbarGutterStable || shouldShowScrollbarX(node) || shouldShowScrollbarY(node))) {
        return std::nullopt;
    }

    const float childX = x + node.scrollX;
    const float childY = y + node.scrollY;
    if (requiresZIndexOrdering(node)) {
        const std::vector<Node*> orderedChildren = childrenInPaintOrder(node);
        for (auto it = orderedChildren.rbegin(); it != orderedChildren.rend(); ++it) {
            if (std::optional<ScrollbarHit> hit = scrollbarHitTest(**it, childX, childY)) {
                return hit;
            }
        }
    } else {
        for (auto it = node.children.rbegin(); it != node.children.rend(); ++it) {
            if (std::optional<ScrollbarHit> hit = scrollbarHitTest(**it, childX, childY)) {
                return hit;
            }
        }
    }
    return std::nullopt;
}

bool updateScrollFromScrollbar(Node& node, ScrollbarAxis axis, float pointer, float dragOffset) {
    std::optional<ScrollbarGeometry> geometry = scrollbarGeometry(node, axis);
    if (!geometry || geometry->maxScroll <= 0.0f) {
        return false;
    }

    const float travel = std::max(0.0f, geometry->trackLength - geometry->thumbLength);
    if (travel <= 0.0f) {
        return false;
    }

    const float thumbStart = clampf(pointer - dragOffset,
                                    geometry->trackStart,
                                    geometry->trackStart + travel);
    const float next = (thumbStart - geometry->trackStart) / travel * geometry->maxScroll;
    if (axis == ScrollbarAxis::Vertical) {
        const float clamped = clampf(next, 0.0f, geometry->maxScroll);
        const bool changed = clamped != node.scrollY;
        node.scrollY = clamped;
        return changed;
    }

    const float clamped = clampf(next, 0.0f, geometry->maxScroll);
    const bool changed = clamped != node.scrollX;
    node.scrollX = clamped;
    return changed;
}

ElementEvent makeElementEvent(ElementEventType type, const Node& node, const Event& source, float x, float y) {
    ElementEvent event;
    event.type = type;
    event.tag = node.tag;
    event.id = node.id;
    event.classes = node.classes;
    event.action = node.action;
    event.text = node.text;
    if (isSelectNode(node)) {
        const std::vector<const Node*> options = selectOptions(node);
        if (isMultipleSelect(node)) {
            for (size_t index : node.selectedOptionIndices) {
                if (index < options.size()) {
                    event.selectedValues.push_back(optionValue(*options[index]));
                }
            }
        }
        if (node.selectedOptionIndex && *node.selectedOptionIndex < options.size()) {
            event.text = optionLabel(*options[*node.selectedOptionIndex]);
        }
    }
    event.value = isContentEditableEditingHost(node)
        ? editableTextContent(node)
        : node.value;
    if (isCheckableNode(node) && !node.attributes.contains("value")) {
        event.value = "on";
    }
    event.checked = node.checked;
    event.x = x;
    event.y = y;
    event.elementX = node.layout.x;
    event.elementY = node.layout.y;
    event.elementWidth = node.layout.w;
    event.elementHeight = node.layout.h;
    event.scrollX = node.scrollX;
    event.scrollY = node.scrollY;
    event.button = source.button;
    event.key = source.key;
    event.shiftKey = source.shiftKey;
    event.ctrlKey = source.ctrlKey;
    event.wheelDelta = source.wheelDelta;
    return event;
}

ElementEvent makeSelectableLinkEvent(const Node& node,
                                     const Node::TextLink& link,
                                     const Event& source,
                                     float x,
                                     float y) {
    ElementEvent event = makeElementEvent(ElementEventType::Click, node, source, x, y);
    event.action = link.action;
    event.value = selectableTextValue(node);
    if (link.start < link.end && link.end <= event.value.size()) {
        event.text = event.value.substr(link.start, link.end - link.start);
    }
    return event;
}

std::optional<size_t> selectOptionIndex(const Node& select,
                                        const Node* option) {
    if (!option) {
        return std::nullopt;
    }
    const std::vector<const Node*> options = selectOptions(select);
    const auto found = std::find(options.begin(), options.end(), option);
    if (found == options.end()) {
        return std::nullopt;
    }
    return static_cast<size_t>(std::distance(options.begin(), found));
}

std::optional<size_t> enabledSelectOptionFrom(const Node& select,
                                              size_t start,
                                              int direction) {
    const std::vector<const Node*> options = selectOptions(select);
    if (options.empty()) {
        return std::nullopt;
    }
    size_t index = std::min(start, options.size() - 1);
    while (true) {
        if (!isOptionDisabled(*options[index])) {
            return index;
        }
        if (direction < 0) {
            if (index == 0) {
                return std::nullopt;
            }
            --index;
        } else {
            ++index;
            if (index >= options.size()) {
                return std::nullopt;
            }
        }
    }
}

std::optional<size_t> adjacentEnabledSelectOption(const Node& select,
                                                  size_t current,
                                                  int direction) {
    const std::vector<const Node*> options = selectOptions(select);
    if (options.empty()) {
        return std::nullopt;
    }
    if (direction < 0) {
        if (current == 0) {
            return std::nullopt;
        }
        return enabledSelectOptionFrom(select, current - 1, direction);
    }
    if (current + 1 >= options.size()) {
        return std::nullopt;
    }
    return enabledSelectOptionFrom(select, current + 1, direction);
}

float selectListRowHeight(const Node& select) {
    return std::max(
        20.0f,
        select.style.fontSize * select.style.lineHeight + 4.0f);
}

size_t selectListVisibleRowCount(const Node& select) {
    const size_t requested = selectVisibleOptionCount(select);
    if (select.layout.h <= 0.0f) {
        return requested;
    }
    const float rowHeight = selectListRowHeight(select);
    const float contentHeight = std::max(
        0.0f,
        select.layout.h - select.resolvedPadding.top -
            select.resolvedPadding.bottom);
    const size_t heightRows = std::max<size_t>(
        1,
        static_cast<size_t>(std::floor(contentHeight / rowHeight)));
    return std::min(requested, heightRows);
}

std::optional<size_t> selectListOptionAtPoint(const Node& select,
                                              float x,
                                              float y) {
    if (!isSelectListBox(select) || !select.layout.contains(x, y)) {
        return std::nullopt;
    }
    const float rowHeight = selectListRowHeight(select);
    const float contentTop = select.layout.y + select.resolvedPadding.top;
    if (y < contentTop || rowHeight <= 0.0f) {
        return std::nullopt;
    }
    const size_t row = static_cast<size_t>((y - contentTop) / rowHeight);
    const size_t visible = selectListVisibleRowCount(select);
    if (row >= visible) {
        return std::nullopt;
    }
    const size_t optionIndex = select.selectPopupFirstOption + row;
    return optionIndex < selectOptions(select).size()
        ? std::optional<size_t>(optionIndex)
        : std::nullopt;
}

bool scrollSelectListOptionIntoView(Node& select, size_t optionIndex) {
    const size_t visible = selectListVisibleRowCount(select);
    if (visible == 0) {
        return false;
    }
    const size_t previous = select.selectPopupFirstOption;
    if (optionIndex < select.selectPopupFirstOption) {
        select.selectPopupFirstOption = optionIndex;
    } else if (optionIndex >= select.selectPopupFirstOption + visible) {
        select.selectPopupFirstOption = optionIndex - visible + 1;
    }
    return previous != select.selectPopupFirstOption;
}

void collectRadioGroup(Node& node,
                       std::string_view name,
                       std::vector<Node*>& radios) {
    const auto nodeName = node.attributes.find("name");
    if (isRadioNode(node) && nodeName != node.attributes.end() &&
        nodeName->second == name && !node.attributes.contains("disabled")) {
        radios.push_back(&node);
    }
    for (auto& child : node.children) {
        collectRadioGroup(*child, name, radios);
    }
}

Node* adjacentRadioInGroup(Node& radio, int direction) {
    const auto name = radio.attributes.find("name");
    if (name == radio.attributes.end() || name->second.empty()) {
        return nullptr;
    }
    Node* root = &radio;
    while (root->parent) {
        root = root->parent;
    }
    std::vector<Node*> radios;
    collectRadioGroup(*root, name->second, radios);
    const auto current = std::find(radios.begin(), radios.end(), &radio);
    if (current == radios.end() || radios.size() < 2) {
        return nullptr;
    }
    const size_t index = static_cast<size_t>(
        std::distance(radios.begin(), current));
    if (direction < 0) {
        return radios[index == 0 ? radios.size() - 1 : index - 1];
    }
    return radios[(index + 1) % radios.size()];
}

bool isUtf8Continuation(unsigned char ch) {
    return (ch & 0xC0) == 0x80;
}

size_t clampUtf8Index(const std::string& value, size_t index) {
    index = std::min(index, value.size());
    while (index > 0 && index < value.size() && isUtf8Continuation(static_cast<unsigned char>(value[index]))) {
        --index;
    }
    return index;
}

size_t previousUtf8Index(const std::string& value, size_t index) {
    index = clampUtf8Index(value, index);
    if (index == 0) {
        return 0;
    }
    --index;
    while (index > 0 && isUtf8Continuation(static_cast<unsigned char>(value[index]))) {
        --index;
    }
    return index;
}

size_t nextUtf8Index(const std::string& value, size_t index) {
    index = clampUtf8Index(value, index);
    if (index >= value.size()) {
        return value.size();
    }
    ++index;
    while (index < value.size() && isUtf8Continuation(static_cast<unsigned char>(value[index]))) {
        ++index;
    }
    return index;
}

struct TextLine {
    size_t start = 0;
    size_t end = 0;
};

struct EditableLineCacheEntry {
    uint64_t revision = 0;
    size_t size = 0;
    std::vector<TextLine> lines;
};

void buildEditableLines(std::string_view value, std::vector<TextLine>& lines) {
    lines.clear();
    size_t start = 0;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\n') {
            lines.push_back({start, i});
            start = i + 1;
        }
    }
    lines.push_back({start, value.size()});
}

float editableLineHeight(const Node& node) {
    return std::max(12.0f, node.style.fontSize * node.style.lineHeight);
}

size_t currentLineStart(const std::string& value, size_t cursor) {
    cursor = clampUtf8Index(value, cursor);
    if (cursor == 0) {
        return 0;
    }
    const size_t newline = value.rfind('\n', cursor - 1);
    return newline == std::string::npos ? 0 : newline + 1;
}

size_t currentLineEnd(const std::string& value, size_t cursor) {
    cursor = clampUtf8Index(value, cursor);
    const size_t newline = value.find('\n', cursor);
    return newline == std::string::npos ? value.size() : newline;
}

size_t utf8ColumnAtIndex(std::string_view value,
                         size_t lineStart,
                         size_t index) {
    size_t column = 0;
    size_t cursor = std::min(lineStart, value.size());
    const size_t end = std::min(index, value.size());
    while (cursor < end) {
        ++cursor;
        while (cursor < end &&
               isUtf8Continuation(
                   static_cast<unsigned char>(value[cursor]))) {
            ++cursor;
        }
        ++column;
    }
    return column;
}

size_t utf8IndexAtColumn(std::string_view value,
                         size_t lineStart,
                         size_t lineEnd,
                         size_t column) {
    size_t index = std::min(lineStart, value.size());
    const size_t end = std::min(lineEnd, value.size());
    while (index < end && column > 0) {
        ++index;
        while (index < end &&
               isUtf8Continuation(
                   static_cast<unsigned char>(value[index]))) {
            ++index;
        }
        --column;
    }
    return std::min(index, end);
}

void clampInputCursor(Node& node) {
    node.cursorIndex = clampUtf8Index(node.value, node.cursorIndex);
    node.selectionAnchor = clampUtf8Index(node.value, node.selectionAnchor);
    node.selectionStart = clampUtf8Index(node.value, node.selectionStart);
    node.selectionEnd = clampUtf8Index(node.value, node.selectionEnd);
    if (node.selectionStart > node.selectionEnd) {
        std::swap(node.selectionStart, node.selectionEnd);
    }
}

bool hasInputSelection(const Node& node) {
    return node.selectionStart != node.selectionEnd;
}

void pushInputUndo(Node& node) {
    if (!isEditableNode(&node)) {
        return;
    }
    constexpr size_t kMaxUndoSteps = 128;
    clampInputCursor(node);
    Node::InputSnapshot snapshot;
    snapshot.value = node.value;
    snapshot.cursorIndex = node.cursorIndex;
    snapshot.selectionAnchor = node.selectionAnchor;
    snapshot.selectionStart = node.selectionStart;
    snapshot.selectionEnd = node.selectionEnd;
    node.undoStack.push_back(std::move(snapshot));
    if (node.undoStack.size() > kMaxUndoSteps) {
        node.undoStack.erase(node.undoStack.begin());
    }
}

void markTextChanged(Node& node) {
    syncContentEditablePlaceholder(node);
    ++node.textRevision;
}

bool restoreInputUndo(Node& node) {
    if (!isEditableNode(&node) || node.undoStack.empty()) {
        return false;
    }
    Node::InputSnapshot snapshot = std::move(node.undoStack.back());
    node.undoStack.pop_back();
    node.value = std::move(snapshot.value);
    node.cursorIndex = snapshot.cursorIndex;
    node.selectionAnchor = snapshot.selectionAnchor;
    node.selectionStart = snapshot.selectionStart;
    node.selectionEnd = snapshot.selectionEnd;
    node.compositionText.clear();
    clampInputCursor(node);
    markTextChanged(node);
    return true;
}

bool clearInputSelection(Node& node) {
    const size_t oldCursor = node.cursorIndex;
    const size_t oldAnchor = node.selectionAnchor;
    const size_t oldStart = node.selectionStart;
    const size_t oldEnd = node.selectionEnd;
    clampInputCursor(node);
    node.selectionAnchor = node.cursorIndex;
    node.selectionStart = node.cursorIndex;
    node.selectionEnd = node.cursorIndex;
    return oldCursor != node.cursorIndex ||
           oldAnchor != node.selectionAnchor ||
           oldStart != node.selectionStart ||
           oldEnd != node.selectionEnd;
}

bool setInputCursor(Node& node, size_t index) {
    const size_t oldCursor = node.cursorIndex;
    const size_t oldAnchor = node.selectionAnchor;
    const size_t oldStart = node.selectionStart;
    const size_t oldEnd = node.selectionEnd;
    node.cursorIndex = clampUtf8Index(node.value, index);
    clearInputSelection(node);
    return oldCursor != node.cursorIndex ||
           oldAnchor != node.selectionAnchor ||
           oldStart != node.selectionStart ||
           oldEnd != node.selectionEnd;
}

bool setInputSelection(Node& node, size_t anchor, size_t cursor) {
    const size_t nextAnchor = clampUtf8Index(node.value, anchor);
    const size_t nextCursor = clampUtf8Index(node.value, cursor);
    const size_t nextStart = std::min(nextAnchor, nextCursor);
    const size_t nextEnd = std::max(nextAnchor, nextCursor);
    const bool changed = node.selectionAnchor != nextAnchor ||
                         node.cursorIndex != nextCursor ||
                         node.selectionStart != nextStart ||
                         node.selectionEnd != nextEnd;
    node.selectionAnchor = nextAnchor;
    node.cursorIndex = nextCursor;
    node.selectionStart = nextStart;
    node.selectionEnd = nextEnd;
    return changed;
}

bool eraseInputSelection(Node& node) {
    if (!isEditableNode(&node)) {
        return false;
    }
    clampInputCursor(node);
    if (!hasInputSelection(node)) {
        return false;
    }
    pushInputUndo(node);
    node.value.erase(node.selectionStart, node.selectionEnd - node.selectionStart);
    node.cursorIndex = node.selectionStart;
    node.compositionText.clear();
    clearInputSelection(node);
    markTextChanged(node);
    return true;
}

bool insertInputText(Node& node, std::string_view text) {
    if (!isEditableNode(&node) || text.empty()) {
        return false;
    }
    clampInputCursor(node);
    pushInputUndo(node);
    if (hasInputSelection(node)) {
        node.value.erase(node.selectionStart, node.selectionEnd - node.selectionStart);
        node.cursorIndex = node.selectionStart;
        clearInputSelection(node);
    }
    node.compositionText.clear();
    node.value.insert(node.cursorIndex, text.data(), text.size());
    node.cursorIndex += text.size();
    clearInputSelection(node);
    markTextChanged(node);
    return true;
}

bool erasePreviousInputChar(Node& node) {
    if (!isEditableNode(&node) || node.value.empty()) {
        return false;
    }
    clampInputCursor(node);
    if (eraseInputSelection(node)) {
        return true;
    }
    const size_t previous = previousUtf8Index(node.value, node.cursorIndex);
    if (previous == node.cursorIndex) {
        return false;
    }
    pushInputUndo(node);
    node.value.erase(previous, node.cursorIndex - previous);
    node.cursorIndex = previous;
    node.compositionText.clear();
    clearInputSelection(node);
    markTextChanged(node);
    return true;
}

bool eraseNextInputChar(Node& node) {
    if (!isEditableNode(&node) || node.value.empty()) {
        return false;
    }
    clampInputCursor(node);
    if (eraseInputSelection(node)) {
        return true;
    }
    const size_t next = nextUtf8Index(node.value, node.cursorIndex);
    if (next == node.cursorIndex) {
        return false;
    }
    pushInputUndo(node);
    node.value.erase(node.cursorIndex, next - node.cursorIndex);
    node.compositionText.clear();
    clearInputSelection(node);
    markTextChanged(node);
    return true;
}

std::string selectedInputText(const Node& node) {
    if (!isEditableNode(&node) || node.selectionStart >= node.selectionEnd || node.selectionEnd > node.value.size()) {
        return {};
    }
    return node.value.substr(node.selectionStart, node.selectionEnd - node.selectionStart);
}

const std::string& selectableTextValue(const Node& node) {
    return !node.value.empty() ? node.value : node.text;
}

bool hasSelectableSelection(const Node& node) {
    const std::string& value = selectableTextValue(node);
    return isSelectableTextNode(&node) &&
           node.selectionStart < node.selectionEnd &&
           node.selectionEnd <= value.size();
}

std::string selectedSelectableText(const Node& node) {
    if (!hasSelectableSelection(node)) {
        return {};
    }
    const std::string& value = selectableTextValue(node);
    return value.substr(node.selectionStart, node.selectionEnd - node.selectionStart);
}

bool selectAllInput(Node& node) {
    if (!isEditableNode(&node) || node.value.empty()) {
        return false;
    }
    node.selectionAnchor = 0;
    node.selectionStart = 0;
    node.selectionEnd = node.value.size();
    node.cursorIndex = node.value.size();
    return true;
}

bool clearSelectableSelection(Node& node) {
    if (!isSelectableTextNode(&node) ||
        (node.cursorIndex == 0 && node.selectionAnchor == 0 && node.selectionStart == 0 && node.selectionEnd == 0)) {
        return false;
    }
    node.cursorIndex = 0;
    node.selectionAnchor = 0;
    node.selectionStart = 0;
    node.selectionEnd = 0;
    return true;
}

bool setSelectableCursor(Node& node, size_t index) {
    const std::string& value = selectableTextValue(node);
    const size_t nextCursor = clampUtf8Index(value, index);
    const bool changed = node.cursorIndex != nextCursor ||
                         node.selectionAnchor != nextCursor ||
                         node.selectionStart != nextCursor ||
                         node.selectionEnd != nextCursor;
    node.cursorIndex = nextCursor;
    node.selectionAnchor = nextCursor;
    node.selectionStart = nextCursor;
    node.selectionEnd = nextCursor;
    return changed;
}

bool setSelectableSelection(Node& node, size_t anchor, size_t cursor) {
    const std::string& value = selectableTextValue(node);
    const size_t nextAnchor = clampUtf8Index(value, anchor);
    const size_t nextCursor = clampUtf8Index(value, cursor);
    const size_t nextStart = std::min(nextAnchor, nextCursor);
    const size_t nextEnd = std::max(nextAnchor, nextCursor);
    const bool changed = node.selectionAnchor != nextAnchor ||
                         node.cursorIndex != nextCursor ||
                         node.selectionStart != nextStart ||
                         node.selectionEnd != nextEnd;
    node.selectionAnchor = nextAnchor;
    node.cursorIndex = nextCursor;
    node.selectionStart = nextStart;
    node.selectionEnd = nextEnd;
    return changed;
}

bool selectAllSelectable(Node& node) {
    if (!isSelectableTextNode(&node)) {
        return false;
    }
    const std::string& value = selectableTextValue(node);
    if (value.empty()) {
        return false;
    }
    node.selectionAnchor = 0;
    node.selectionStart = 0;
    node.selectionEnd = value.size();
    node.cursorIndex = value.size();
    return true;
}

bool isAsciiWordByte(unsigned char ch) {
    return std::isalnum(ch) != 0 || ch == '_';
}

bool isAsciiSpaceByte(unsigned char ch) {
    return std::isspace(ch) != 0;
}

void selectInputWordAt(Node& node, size_t index) {
    if (!isEditableNode(&node) || node.value.empty()) {
        return;
    }
    index = clampUtf8Index(node.value, index);
    if (index == node.value.size() && index > 0) {
        index = previousUtf8Index(node.value, index);
    }
    const unsigned char ch = static_cast<unsigned char>(node.value[index]);
    size_t start = index;
    size_t end = nextUtf8Index(node.value, index);
    if (ch < 0x80 && isAsciiWordByte(ch)) {
        while (start > 0) {
            const size_t previous = previousUtf8Index(node.value, start);
            const unsigned char prev = static_cast<unsigned char>(node.value[previous]);
            if (prev >= 0x80 || !isAsciiWordByte(prev)) {
                break;
            }
            start = previous;
        }
        while (end < node.value.size()) {
            const unsigned char next = static_cast<unsigned char>(node.value[end]);
            if (next >= 0x80 || !isAsciiWordByte(next)) {
                break;
            }
            end = nextUtf8Index(node.value, end);
        }
    } else if (ch < 0x80 && isAsciiSpaceByte(ch)) {
        while (start > 0) {
            const size_t previous = previousUtf8Index(node.value, start);
            const unsigned char prev = static_cast<unsigned char>(node.value[previous]);
            if (prev >= 0x80 || !isAsciiSpaceByte(prev)) {
                break;
            }
            start = previous;
        }
        while (end < node.value.size()) {
            const unsigned char next = static_cast<unsigned char>(node.value[end]);
            if (next >= 0x80 || !isAsciiSpaceByte(next)) {
                break;
            }
            end = nextUtf8Index(node.value, end);
        }
    }
    setInputSelection(node, start, end);
}

void selectSelectableWordAt(Node& node, size_t index) {
    const std::string& value = selectableTextValue(node);
    if (!isSelectableTextNode(&node) || value.empty()) {
        return;
    }
    index = clampUtf8Index(value, index);
    if (index == value.size() && index > 0) {
        index = previousUtf8Index(value, index);
    }
    const unsigned char ch = static_cast<unsigned char>(value[index]);
    size_t start = index;
    size_t end = nextUtf8Index(value, index);
    if (ch < 0x80 && isAsciiWordByte(ch)) {
        while (start > 0) {
            const size_t previous = previousUtf8Index(value, start);
            const unsigned char prev = static_cast<unsigned char>(value[previous]);
            if (prev >= 0x80 || !isAsciiWordByte(prev)) {
                break;
            }
            start = previous;
        }
        while (end < value.size()) {
            const unsigned char next = static_cast<unsigned char>(value[end]);
            if (next >= 0x80 || !isAsciiWordByte(next)) {
                break;
            }
            end = nextUtf8Index(value, end);
        }
    } else if (ch < 0x80 && isAsciiSpaceByte(ch)) {
        while (start > 0) {
            const size_t previous = previousUtf8Index(value, start);
            const unsigned char prev = static_cast<unsigned char>(value[previous]);
            if (prev >= 0x80 || !isAsciiSpaceByte(prev)) {
                break;
            }
            start = previous;
        }
        while (end < value.size()) {
            const unsigned char next = static_cast<unsigned char>(value[end]);
            if (next >= 0x80 || !isAsciiSpaceByte(next)) {
                break;
            }
            end = nextUtf8Index(value, end);
        }
    }
    setSelectableSelection(node, start, end);
}

std::string singleLineText(std::string text) {
    for (char& ch : text) {
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            ch = ' ';
        }
    }
    return text;
}

bool nearlyEqual(float lhs, float rhs) {
    return std::abs(lhs - rhs) <= 0.001f;
}

float mix(float from, float to, float t) {
    return from + (to - from) * t;
}

Length mixLength(const Length& from, const Length& to, float amount);

bool sameLength(const Length& lhs, const Length& rhs) {
    return lhs.unit == rhs.unit && nearlyEqual(lhs.value, rhs.value);
}

bool sameOptionalLength(const std::optional<Length>& lhs,
                        const std::optional<Length>& rhs) {
    if (lhs.has_value() != rhs.has_value()) {
        return false;
    }
    return !lhs || sameLength(*lhs, *rhs);
}

bool canInterpolateLength(const std::optional<Length>& from,
                          const std::optional<Length>& to) {
    return from &&
           to &&
           from->unit != LengthUnit::Auto &&
           from->unit == to->unit;
}

bool sameTransformOperation(const TransformOperation& lhs,
                            const TransformOperation& rhs) {
    return lhs.kind == rhs.kind &&
           sameLength(lhs.translateX, rhs.translateX) &&
           sameLength(lhs.translateY, rhs.translateY) &&
           nearlyEqual(lhs.scaleX, rhs.scaleX) &&
           nearlyEqual(lhs.scaleY, rhs.scaleY) &&
           nearlyEqual(lhs.rotateDeg, rhs.rotateDeg);
}

bool sameTransform(const Transform& lhs, const Transform& rhs) {
    if (lhs.operations.size() != rhs.operations.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.operations.size(); ++i) {
        if (!sameTransformOperation(lhs.operations[i], rhs.operations[i])) {
            return false;
        }
    }
    return true;
}

TransformOperation identityOperationFor(const TransformOperation& operation) {
    TransformOperation identity;
    identity.kind = operation.kind;
    if (operation.kind == TransformOperationKind::Translate) {
        identity.translateX.unit = operation.translateX.unit;
        identity.translateY.unit = operation.translateY.unit;
    }
    return identity;
}

TransformOperation mixTransformOperation(const TransformOperation& from,
                                         const TransformOperation& to,
                                         float amount) {
    TransformOperation mixed = to;
    mixed.translateX = mixLength(from.translateX, to.translateX, amount);
    mixed.translateY = mixLength(from.translateY, to.translateY, amount);
    mixed.scaleX = mix(from.scaleX, to.scaleX, amount);
    mixed.scaleY = mix(from.scaleY, to.scaleY, amount);
    mixed.rotateDeg = mix(from.rotateDeg, to.rotateDeg, amount);
    return mixed;
}

bool compatibleTransformOperations(const Transform& from, const Transform& to) {
    if (from.operations.empty() || to.operations.empty()) {
        return true;
    }
    if (from.operations.size() != to.operations.size()) {
        return false;
    }
    for (size_t i = 0; i < from.operations.size(); ++i) {
        if (from.operations[i].kind != to.operations[i].kind) {
            return false;
        }
    }
    return true;
}

Transform mixTransform(const Transform& from, const Transform& to, float t) {
    Transform mixed;
    if (!compatibleTransformOperations(from, to)) {
        return t < 1.0f ? from : to;
    }

    const std::vector<TransformOperation>& operations =
        from.operations.empty() ? to.operations : from.operations;
    mixed.operations.reserve(operations.size());
    for (size_t i = 0; i < operations.size(); ++i) {
        const TransformOperation& fromOperation =
            from.operations.empty() ? identityOperationFor(to.operations[i])
                                    : from.operations[i];
        const TransformOperation& toOperation =
            to.operations.empty() ? identityOperationFor(from.operations[i])
                                  : to.operations[i];
        mixed.operations.push_back(
            mixTransformOperation(fromOperation, toOperation, t));
    }
    return mixed;
}

CubicBezier bezierForKeyword(Easing easing) {
    switch (easing) {
    case Easing::Linear:
        return CubicBezier{0.0f, 0.0f, 1.0f, 1.0f};
    case Easing::EaseIn:
        return CubicBezier{0.42f, 0.0f, 1.0f, 1.0f};
    case Easing::EaseOut:
        return CubicBezier{0.0f, 0.0f, 0.58f, 1.0f};
    case Easing::EaseInOut:
        return CubicBezier{0.42f, 0.0f, 0.58f, 1.0f};
    case Easing::Ease:
    default:
        return CubicBezier{0.25f, 0.1f, 0.25f, 1.0f};
    }
}

float cubicBezierComponent(float a, float b, float t) {
    const float inv = 1.0f - t;
    return 3.0f * inv * inv * t * a +
           3.0f * inv * t * t * b +
           t * t * t;
}

float cubicBezierDerivative(float a, float b, float t) {
    const float inv = 1.0f - t;
    return 3.0f * inv * inv * a +
           6.0f * inv * t * (b - a) +
           3.0f * t * t * (1.0f - b);
}

float cubicBezierValue(const CubicBezier& curve, float progress) {
    float t = progress;
    for (int i = 0; i < 8; ++i) {
        const float x = cubicBezierComponent(curve.x1, curve.x2, t) - progress;
        const float dx = cubicBezierDerivative(curve.x1, curve.x2, t);
        if (std::abs(x) < 0.000001f || std::abs(dx) < 0.000001f) {
            break;
        }
        t = clampf(t - x / dx, 0.0f, 1.0f);
    }

    float lo = 0.0f;
    float hi = 1.0f;
    for (int i = 0; i < 16; ++i) {
        const float x = cubicBezierComponent(curve.x1, curve.x2, t);
        if (std::abs(x - progress) < 0.000001f) {
            break;
        }
        if (x < progress) {
            lo = t;
        } else {
            hi = t;
        }
        t = (lo + hi) * 0.5f;
    }
    return cubicBezierComponent(curve.y1, curve.y2, t);
}

float easingValue(const EasingFunction& easing, float t) {
    t = clampf(t, 0.0f, 1.0f);
    return cubicBezierValue(easing.cubicBezier.value_or(
                                bezierForKeyword(easing.keyword)),
                            t);
}

bool transitionMatches(const TransitionDefinition& transition, TransitionProperty property) {
    return transition.property == TransitionProperty::All || transition.property == property;
}

std::optional<TransitionDefinition> transitionFor(const Style& style, TransitionProperty property) {
    for (const TransitionDefinition& transition : style.transitions) {
        if (transitionMatches(transition, property)) {
            return transition;
        }
    }
    return std::nullopt;
}

struct ActiveAnimation {
    Node* node = nullptr;
    TransitionProperty property = TransitionProperty::Opacity;
    Length fromHeight;
    Length toHeight;
    float fromOpacity = 1.0f;
    float toOpacity = 1.0f;
    Transform fromTransform;
    Transform toTransform;
    double startSeconds = 0.0;
    float durationSeconds = 0.0f;
    float delaySeconds = 0.0f;
    EasingFunction easing;
};

struct ActiveKeyframeAnimation {
    Node* node = nullptr;
    size_t animationIndex = 0;
    AnimationDefinition definition;
    double startSeconds = 0.0;
    std::optional<double> pauseStartedSeconds;
    double pausedSeconds = 0.0;
};

struct KeyframeAnimationSample {
    bool applies = false;
    bool needsFrame = false;
    bool hasBackgroundPosition = false;
    bool hasOpacity = false;
    bool hasTransform = false;
    BackgroundPosition position;
    float opacity = 1.0f;
    Transform transform;
};

struct StyleSnapshot {
    Node* node = nullptr;
    std::optional<Length> renderedHeight;
    std::optional<Length> targetHeight;
    float renderedOpacity = 1.0f;
    float targetOpacity = 1.0f;
    Transform renderedTransform;
    Transform targetTransform;
};

bool sameAnimationTiming(const AnimationTimingFunction& lhs,
                         const AnimationTimingFunction& rhs) {
    return lhs.kind == rhs.kind &&
           lhs.easing == rhs.easing &&
           lhs.steps == rhs.steps &&
           lhs.stepPosition == rhs.stepPosition;
}

bool sameAnimationDefinition(const AnimationDefinition& lhs,
                             const AnimationDefinition& rhs) {
    return lhs.name == rhs.name &&
           nearlyEqual(lhs.durationSeconds, rhs.durationSeconds) &&
           nearlyEqual(lhs.delaySeconds, rhs.delaySeconds) &&
           nearlyEqual(lhs.iterationCount, rhs.iterationCount) &&
           sameAnimationTiming(lhs.timing, rhs.timing) &&
           lhs.direction == rhs.direction &&
           lhs.fillMode == rhs.fillMode;
}

bool fillsBackwards(AnimationFillMode fillMode) {
    return fillMode == AnimationFillMode::Backwards ||
           fillMode == AnimationFillMode::Both;
}

bool fillsForwards(AnimationFillMode fillMode) {
    return fillMode == AnimationFillMode::Forwards ||
           fillMode == AnimationFillMode::Both;
}

float directedAnimationProgress(float progress,
                                size_t iterationIndex,
                                AnimationDirection direction) {
    bool reverse = direction == AnimationDirection::Reverse;
    if (direction == AnimationDirection::Alternate) {
        reverse = iterationIndex % 2 == 1;
    } else if (direction == AnimationDirection::AlternateReverse) {
        reverse = iterationIndex % 2 == 0;
    }
    return reverse ? 1.0f - progress : progress;
}

float animationTimingValue(const AnimationTimingFunction& timing, float progress) {
    progress = clampf(progress, 0.0f, 1.0f);
    if (timing.kind == AnimationTimingKind::Easing) {
        return easingValue(timing.easing, progress);
    }

    const float stepCount = static_cast<float>(std::max(1, timing.steps));
    if (timing.stepPosition == AnimationStepPosition::Start) {
        return clampf((std::floor(progress * stepCount) + 1.0f) / stepCount,
                      0.0f,
                      1.0f);
    }
    if (progress >= 1.0f) {
        return 1.0f;
    }
    return clampf(std::floor(progress * stepCount) / stepCount, 0.0f, 1.0f);
}

Length mixLength(const Length& from, const Length& to, float amount) {
    if (from.unit != to.unit) {
        return amount < 1.0f ? from : to;
    }
    return Length{mix(from.value, to.value, amount), from.unit};
}

BackgroundPosition mixBackgroundPosition(const BackgroundPosition& from,
                                         const BackgroundPosition& to,
                                         float amount) {
    return {
        mixLength(from.x, to.x, amount),
        mixLength(from.y, to.y, amount),
    };
}

BackgroundPosition keyframePosition(const Keyframe& frame,
                                    const BackgroundPosition& fallback) {
    return frame.style.flags.backgroundPosition
               ? frame.style.backgroundPosition
               : fallback;
}

float keyframeOpacity(const Keyframe& frame, float fallback) {
    return frame.style.flags.opacity ? frame.style.opacity : fallback;
}

Transform keyframeTransform(const Keyframe& frame, const Transform& fallback) {
    return frame.style.flags.transform ? frame.style.transform : fallback;
}

bool hasBackgroundPositionFrames(const KeyframesDefinition& keyframes) {
    return std::any_of(keyframes.frames.begin(),
                       keyframes.frames.end(),
                       [](const Keyframe& frame) {
                           return frame.style.flags.backgroundPosition;
                       });
}

bool hasOpacityFrames(const KeyframesDefinition& keyframes) {
    return std::any_of(keyframes.frames.begin(),
                       keyframes.frames.end(),
                       [](const Keyframe& frame) {
                           return frame.style.flags.opacity;
                       });
}

bool hasTransformFrames(const KeyframesDefinition& keyframes) {
    return std::any_of(keyframes.frames.begin(),
                       keyframes.frames.end(),
                       [](const Keyframe& frame) {
                           return frame.style.flags.transform;
                       });
}

std::pair<const Keyframe*, const Keyframe*> keyframeSpan(
    const KeyframesDefinition& keyframes,
    float progress) {
    if (keyframes.frames.empty()) {
        return {nullptr, nullptr};
    }
    if (progress <= keyframes.frames.front().offset) {
        const Keyframe& frame = keyframes.frames.front();
        return {&frame, &frame};
    }
    if (progress >= keyframes.frames.back().offset) {
        const Keyframe& frame = keyframes.frames.back();
        return {&frame, &frame};
    }

    const auto upper = std::upper_bound(
        keyframes.frames.begin(),
        keyframes.frames.end(),
        progress,
        [](float value, const Keyframe& frame) {
            return value < frame.offset;
        });
    return {&*(upper - 1), &*upper};
}

float localKeyframeProgress(const Keyframe& from,
                            const Keyframe& to,
                            const AnimationTimingFunction& timing,
                            float progress) {
    if (&from == &to || nearlyEqual(from.offset, to.offset)) {
        return 1.0f;
    }
    const float span = std::max(0.000001f, to.offset - from.offset);
    const float localProgress = (progress - from.offset) / span;
    return animationTimingValue(timing, localProgress);
}

BackgroundPosition evaluateBackgroundPositionKeyframes(
    const KeyframesDefinition& keyframes,
    const BackgroundPosition& fallback,
    const AnimationTimingFunction& timing,
    float progress) {
    if (keyframes.frames.empty()) {
        return fallback;
    }
    const auto [fromFrame, toFrame] = keyframeSpan(keyframes, progress);
    if (!fromFrame || !toFrame) {
        return fallback;
    }
    const float timedProgress =
        localKeyframeProgress(*fromFrame, *toFrame, timing, progress);
    return mixBackgroundPosition(keyframePosition(*fromFrame, fallback),
                                 keyframePosition(*toFrame, fallback),
                                 timedProgress);
}

float evaluateOpacityKeyframes(const KeyframesDefinition& keyframes,
                               float fallback,
                               const AnimationTimingFunction& timing,
                               float progress) {
    if (keyframes.frames.empty()) {
        return fallback;
    }
    const auto [fromFrame, toFrame] = keyframeSpan(keyframes, progress);
    if (!fromFrame || !toFrame) {
        return fallback;
    }
    const float timedProgress =
        localKeyframeProgress(*fromFrame, *toFrame, timing, progress);
    return mix(keyframeOpacity(*fromFrame, fallback),
               keyframeOpacity(*toFrame, fallback),
               timedProgress);
}

Transform evaluateTransformKeyframes(const KeyframesDefinition& keyframes,
                                     const Transform& fallback,
                                     const AnimationTimingFunction& timing,
                                     float progress) {
    if (keyframes.frames.empty()) {
        return fallback;
    }
    const auto [fromFrame, toFrame] = keyframeSpan(keyframes, progress);
    if (!fromFrame || !toFrame) {
        return fallback;
    }
    const float timedProgress =
        localKeyframeProgress(*fromFrame, *toFrame, timing, progress);
    return mixTransform(keyframeTransform(*fromFrame, fallback),
                        keyframeTransform(*toFrame, fallback),
                        timedProgress);
}

void clearAnimatedStyle(Node& node) {
    node.animatedStyle = {};
    node.animatedStyleFlags = {};
    node.hasAnimatedStyle = false;
}

void clearAnimatedStyleTree(Node& node) {
    clearAnimatedStyle(node);
    for (auto& child : node.children) {
        clearAnimatedStyleTree(*child);
    }
}

Style renderedStyle(const Node& node) {
    Style style = node.style;
    if (node.hasAnimatedStyle) {
        if (node.animatedStyleFlags.height) {
            style.height = node.animatedStyle.height;
            style.flags.height = true;
        }
        if (node.animatedStyleFlags.opacity) {
            style.opacity = node.animatedStyle.opacity;
            style.flags.opacity = true;
        }
        if (node.animatedStyleFlags.transform) {
            style.transform = node.animatedStyle.transform;
            style.flags.transform = true;
        }
        if (node.animatedStyleFlags.backgroundPosition) {
            style.backgroundPosition = node.animatedStyle.backgroundPosition;
            style.flags.backgroundPosition = true;
        }
    }
    return style;
}

const ActiveAnimation* activeAnimationFor(const std::vector<ActiveAnimation>& animations,
                                          const Node* node,
                                          TransitionProperty property) {
    const auto it = std::find_if(animations.begin(),
                                 animations.end(),
                                 [node, property](const ActiveAnimation& animation) {
                                     return animation.node == node && animation.property == property;
                                 });
    return it == animations.end() ? nullptr : &*it;
}

void collectStyleSnapshots(const Node& node,
                           const std::vector<ActiveAnimation>& animations,
                           std::vector<StyleSnapshot>& snapshots) {
    const Style currentStyle = renderedStyle(node);
    StyleSnapshot snapshot;
    snapshot.node = const_cast<Node*>(&node);
    snapshot.renderedHeight = currentStyle.height;
    snapshot.renderedOpacity = currentStyle.opacity;
    snapshot.renderedTransform = currentStyle.transform;

    if (const ActiveAnimation* animation =
            activeAnimationFor(animations, &node, TransitionProperty::Height)) {
        snapshot.targetHeight = animation->toHeight;
    } else {
        snapshot.targetHeight = currentStyle.height;
    }
    if (const ActiveAnimation* animation =
            activeAnimationFor(animations, &node, TransitionProperty::Opacity)) {
        snapshot.targetOpacity = animation->toOpacity;
    } else {
        snapshot.targetOpacity = currentStyle.opacity;
    }
    if (const ActiveAnimation* animation =
            activeAnimationFor(animations, &node, TransitionProperty::Transform)) {
        snapshot.targetTransform = animation->toTransform;
    } else {
        snapshot.targetTransform = currentStyle.transform;
    }

    snapshots.push_back(snapshot);
    for (const auto& child : node.children) {
        collectStyleSnapshots(*child, animations, snapshots);
    }
}

const StyleSnapshot* findStyleSnapshot(const std::vector<StyleSnapshot>& snapshots, const Node* node) {
    const auto it = std::find_if(snapshots.begin(),
                                 snapshots.end(),
                                 [node](const StyleSnapshot& snapshot) {
                                     return snapshot.node == node;
                                 });
    return it == snapshots.end() ? nullptr : &*it;
}

void writeAnimatedOpacity(Node& node, float opacity) {
    node.animatedStyle.opacity = clampf(opacity, 0.0f, 1.0f);
    node.animatedStyleFlags.opacity = true;
    node.hasAnimatedStyle = true;
}

void writeAnimatedTransform(Node& node, const Transform& transform) {
    node.animatedStyle.transform = transform;
    node.animatedStyleFlags.transform = true;
    node.hasAnimatedStyle = true;
}

void writeAnimatedHeight(Node& node, const Length& height) {
    node.animatedStyle.height = height;
    node.animatedStyleFlags.height = true;
    node.hasAnimatedStyle = true;
}

void writeAnimatedBackgroundPosition(Node& node,
                                     const BackgroundPosition& position) {
    node.animatedStyle.backgroundPosition = position;
    node.animatedStyleFlags.backgroundPosition = true;
    node.hasAnimatedStyle = true;
}

void removeAnimationFor(std::vector<ActiveAnimation>& animations, const Node* node, TransitionProperty property) {
    animations.erase(std::remove_if(animations.begin(),
                                    animations.end(),
                                    [node, property](const ActiveAnimation& animation) {
                                        return animation.node == node && animation.property == property;
                                    }),
                     animations.end());
}

void clearAnimationsForNode(std::vector<ActiveAnimation>& animations, Node* node) {
    if (!node) {
        return;
    }
    animations.erase(std::remove_if(animations.begin(),
                                    animations.end(),
                                    [node](const ActiveAnimation& animation) {
                                        for (Node* current = animation.node; current; current = current->parent) {
                                            if (current == node) {
                                                return true;
                                            }
                                        }
                                        return false;
                                    }),
                     animations.end());
}

void clearAnimationsForMissingNodes(std::vector<ActiveAnimation>& animations, const Document& document) {
    if (!document.root) {
        animations.clear();
        return;
    }

    animations.erase(std::remove_if(animations.begin(),
                                    animations.end(),
                                    [&document](const ActiveAnimation& animation) {
                                        return !animation.node || !containsNode(*document.root, animation.node);
                                    }),
                     animations.end());
}

void clearKeyframeAnimationsForNode(
    std::vector<ActiveKeyframeAnimation>& animations,
    Node* node) {
    if (!node) {
        return;
    }
    animations.erase(std::remove_if(animations.begin(),
                                    animations.end(),
                                    [node](const ActiveKeyframeAnimation& animation) {
                                        for (Node* current = animation.node;
                                             current;
                                             current = current->parent) {
                                            if (current == node) {
                                                return true;
                                            }
                                        }
                                        return false;
                                    }),
                     animations.end());
}

std::string multilineText(std::string text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') {
                continue;
            }
            out.push_back('\n');
        } else if (ch == '\t') {
            out.push_back(' ');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::string editableText(Node& node, std::string text) {
    return isTextareaNode(&node) ? multilineText(std::move(text)) : singleLineText(std::move(text));
}

bool isDisplayDeclaration(std::string_view declaration) {
    const size_t colon = declaration.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    return lowerAscii(trim(declaration.substr(0, colon))) == "display";
}

bool isPointerEventsDeclaration(std::string_view declaration) {
    const size_t colon = declaration.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    return lowerAscii(trim(declaration.substr(0, colon))) == "pointer-events";
}

std::string styleWithoutDeclaration(std::string_view declarations,
                                    bool (*matches)(std::string_view)) {
    std::string updated;
    size_t start = 0;
    while (start < declarations.size()) {
        const size_t end = declarations.find(';', start);
        const std::string_view declaration =
            end == std::string_view::npos
                ? declarations.substr(start)
                : declarations.substr(start, end - start);
        const std::string trimmed = trim(declaration);
        if (!trimmed.empty() && !matches(trimmed)) {
            if (!updated.empty() && updated.back() != ';') {
                updated += "; ";
            }
            updated += trimmed;
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return updated;
}

std::string styleWithDisplay(std::string_view declarations, bool visible) {
    std::string updated = styleWithoutDeclaration(declarations, isDisplayDeclaration);
    if (!updated.empty() && updated.back() != ';') {
        updated += "; ";
    }
    updated += visible ? "display: flex" : "display: none";
    return updated;
}

std::string styleWithPointerEvents(std::string_view declarations, bool consumesEvents) {
    std::string updated = styleWithoutDeclaration(declarations, isPointerEventsDeclaration);
    if (!updated.empty() && updated.back() != ';') {
        updated += "; ";
    }
    updated += consumesEvents ? "pointer-events: auto" : "pointer-events: none";
    return updated;
}

void syncNodeAttribute(Node& node, const std::string& name, const CssEnvironment& environment) {
    auto it = node.attributes.find(name);
    const bool hasValue = it != node.attributes.end();
    std::string value = hasValue ? it->second : std::string{};

    if (name == "id") {
        node.id = value;
    } else if (name == "class") {
        node.classes = splitWhitespace(value);
    } else if (name == "value") {
        if (isSelectNode(node)) {
            setSelectValue(node, value);
            return;
        }
        value = editableText(node, std::move(value));
        if (node.value != value) {
            node.value = value;
            markTextChanged(node);
        }
        node.numericValue = 0.0f;
        const char* begin = value.data();
        const char* end = value.data() + value.size();
        std::from_chars(begin, end, node.numericValue);
        node.cursorIndex = std::min(node.cursorIndex, node.value.size());
        node.selectionAnchor = std::min(node.selectionAnchor, node.value.size());
        node.selectionStart = std::min(node.selectionStart, node.value.size());
        node.selectionEnd = std::min(node.selectionEnd, node.value.size());
        node.undoStack.clear();
        clampInputCursor(node);
    } else if (name == "checked") {
        node.checked = hasValue;
    } else if (name == "placeholder") {
        node.placeholder = value;
    } else if (name == "max") {
        node.numericMax = 1.0f;
        const char* begin = value.data();
        const char* end = value.data() + value.size();
        std::from_chars(begin, end, node.numericMax);
        node.numericMax = std::max(0.0001f, node.numericMax);
    } else if (name == "src") {
        if (node.src != value) {
            node.src = value;
            node.intrinsicWidth = 0.0f;
            node.intrinsicHeight = 0.0f;
        }
    } else if (name == "data-action") {
        node.action = value;
    } else if (name == "data-links") {
        node.textLinks.clear();
        size_t start = 0;
        while (start <= value.size()) {
            const size_t end = value.find('\n', start);
            const std::string_view row(value.data() + start,
                                       (end == std::string::npos ? value.size() : end) - start);
            const size_t first = row.find(':');
            const size_t second = first == std::string_view::npos
                ? std::string_view::npos
                : row.find(':', first + 1);
            if (first != std::string_view::npos && second != std::string_view::npos) {
                size_t linkStart = 0;
                size_t linkEnd = 0;
                const std::string startText(row.substr(0, first));
                const std::string endText(row.substr(first + 1, second - first - 1));
                const auto startResult = std::from_chars(startText.data(),
                                                         startText.data() + startText.size(),
                                                         linkStart);
                const auto endResult = std::from_chars(endText.data(),
                                                       endText.data() + endText.size(),
                                                       linkEnd);
                const std::string& textValue = selectableTextValue(node);
                if (startResult.ec == std::errc{} &&
                    endResult.ec == std::errc{} &&
                    linkStart < linkEnd &&
                    linkEnd <= textValue.size()) {
                    node.textLinks.push_back(Node::TextLink{
                        linkStart,
                        linkEnd,
                        std::string(row.substr(second + 1)),
                    });
                }
            }
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
        }
    } else if (name == "data-virtual-width") {
        node.virtualContentWidth = 0.0f;
        const char* begin = value.data();
        const char* end = value.data() + value.size();
        std::from_chars(begin, end, node.virtualContentWidth);
        node.virtualContentWidth = std::max(0.0f, node.virtualContentWidth);
    } else if (name == "data-virtual-height") {
        node.virtualContentHeight = 0.0f;
        const char* begin = value.data();
        const char* end = value.data() + value.size();
        std::from_chars(begin, end, node.virtualContentHeight);
        node.virtualContentHeight = std::max(0.0f, node.virtualContentHeight);
    } else if (name == "style") {
        node.inlineStyle = {};
        node.inlineImportantStyle = {};
        if (hasValue) {
            parseInlineStyle(value, node.inlineStyle, node.inlineImportantStyle, environment);
        }
    }
}

void synchronizeOwningSelectForAttribute(Node& node,
                                         std::string_view name) {
    Node* select = owningSelect(&node);
    if (!select || select == &node) {
        return;
    }
    const std::vector<Node*> options = selectOptions(*select);
    const auto found = std::find(options.begin(), options.end(), &node);
    if (found == options.end()) {
        return;
    }
    const size_t optionIndex = static_cast<size_t>(
        std::distance(options.begin(), found));
    if (isMultipleSelect(*select) &&
        (name == "selected" || name == "value")) {
        synchronizeSelectStatesAfterMutation(*select);
        return;
    }
    if (name == "selected" && node.attributes.contains("selected")) {
        selectOptionAt(*select, optionIndex);
    } else if (name == "value" &&
               select->selectedOptionIndex == optionIndex) {
        selectOptionAt(*select, optionIndex);
    } else if (name == "selected" &&
               select->selectedOptionIndex == optionIndex) {
        select->selectedOptionIndex.reset();
        select->highlightedOptionIndex.reset();
        select->value.clear();
        synchronizeSelectStatesAfterMutation(*select);
    }
}

void synchronizeCheckableForAttribute(Node& root,
                                      Node& node,
                                      std::string_view name) {
    if (name == "checked" && isCheckableNode(node)) {
        setCheckableState(node, node.attributes.contains("checked"));
    } else if (name == "type" || name == "name") {
        initializeCheckableStates(root);
    }
}

}  // namespace

class Runtime::Impl {
public:
    explicit Impl(RuntimeOptions runtimeOptions)
        : options(std::move(runtimeOptions)),
          parser(options),
          renderer(options),
          mediaController(options) {}

    [[nodiscard]] Node* mediaNodeById(std::string_view id,
                                      std::string_view expectedTag) {
        if (!hasDocument || !document.root || id.empty()) {
            return nullptr;
        }
        Node* node = findById(*document.root, id);
        return node && node->tag == expectedTag ? node : nullptr;
    }

    [[nodiscard]] const Node* mediaNodeById(
        std::string_view id,
        std::string_view expectedTag) const {
        if (!hasDocument || !document.root || id.empty()) {
            return nullptr;
        }
        const Node* node = findById(*document.root, id);
        return node && node->tag == expectedTag ? node : nullptr;
    }

    bool prepareMediaById(std::string_view id, std::string_view expectedTag) {
        Node* node = mediaNodeById(id, expectedTag);
        if (!node) {
            return false;
        }
        mediaController.sync(document);
        return mediaController.prepare(*node);
    }

    bool playMediaById(std::string_view id, std::string_view expectedTag) {
        Node* node = mediaNodeById(id, expectedTag);
        if (!node) {
            return false;
        }
        mediaController.sync(document);
        return mediaController.play(*node);
    }

    bool pauseMediaById(std::string_view id, std::string_view expectedTag) {
        Node* node = mediaNodeById(id, expectedTag);
        return node && mediaController.pause(*node);
    }

    bool seekMediaById(std::string_view id,
                       std::string_view expectedTag,
                       double seconds) {
        if (!std::isfinite(seconds) || seconds < 0.0) {
            return false;
        }
        Node* node = mediaNodeById(id, expectedTag);
        return node && mediaController.seek(*node, seconds);
    }

    bool setMediaMutedById(std::string_view id,
                           std::string_view expectedTag,
                           bool muted) {
        Node* node = mediaNodeById(id, expectedTag);
        if (!node) {
            return false;
        }
        if (muted) {
            node->attributes["muted"] = {};
        } else {
            node->attributes.erase("muted");
        }
        return mediaController.setMuted(*node, muted);
    }

    [[nodiscard]] std::optional<MediaPlaybackState> mediaStateById(
        std::string_view id,
        std::string_view expectedTag) const {
        return mediaController.stateById(id, expectedTag);
    }

    float logicalWidth() const {
        return static_cast<float>(width) / effectiveScale();
    }

    float logicalHeight() const {
        return static_cast<float>(height) / effectiveScale();
    }

    float userScale() const {
        return std::max(0.1f, options.scale);
    }

    float textScale() const {
        return std::max(0.1f, options.textScale);
    }

    float effectiveScale() const {
        return std::max(
            0.1f,
            std::max(0.1f, dpiScale) * userScale() * textScale());
    }

    bool hasAnimatedKeyframes(const KeyframesDefinition& keyframes) const {
        return std::any_of(keyframes.frames.begin(),
                           keyframes.frames.end(),
                           [](const Keyframe& frame) {
                               return frame.style.flags.backgroundPosition ||
                                      frame.style.flags.opacity ||
                                      frame.style.flags.transform;
                           });
    }

    void collectKeyframeAnimations(
        Node& node,
        double currentTimeSeconds,
        std::vector<ActiveKeyframeAnimation>& nextAnimations) {
        for (size_t index = 0; index < node.style.animations.size(); ++index) {
            const AnimationDefinition& definition = node.style.animations[index];
            const auto keyframesIt = document.keyframes.find(definition.name);
            if (keyframesIt == document.keyframes.end() ||
                !hasAnimatedKeyframes(keyframesIt->second)) {
                continue;
            }

            const auto existing = std::find_if(
                keyframeAnimations.begin(),
                keyframeAnimations.end(),
                [&node, index, &definition](
                    const ActiveKeyframeAnimation& animation) {
                    return animation.node == &node &&
                           animation.animationIndex == index &&
                           sameAnimationDefinition(animation.definition,
                                                   definition);
                });

            ActiveKeyframeAnimation animation;
            if (existing != keyframeAnimations.end()) {
                animation = *existing;
                const bool shouldPause =
                    definition.playState == AnimationPlayState::Paused;
                if (shouldPause && !animation.pauseStartedSeconds) {
                    animation.pauseStartedSeconds = currentTimeSeconds;
                } else if (!shouldPause &&
                           animation.pauseStartedSeconds) {
                    animation.pausedSeconds +=
                        currentTimeSeconds -
                        *animation.pauseStartedSeconds;
                    animation.pauseStartedSeconds.reset();
                }
                animation.definition = definition;
            } else {
                animation.node = &node;
                animation.animationIndex = index;
                animation.definition = definition;
                animation.startSeconds = currentTimeSeconds;
                if (definition.playState == AnimationPlayState::Paused) {
                    animation.pauseStartedSeconds = currentTimeSeconds;
                }
            }
            nextAnimations.push_back(std::move(animation));
        }

        for (auto& child : node.children) {
            collectKeyframeAnimations(
                *child,
                currentTimeSeconds,
                nextAnimations);
        }
    }

    void syncKeyframeAnimations(double currentTimeSeconds) {
        if (!document.root) {
            keyframeAnimations.clear();
            keyframeFramePending = false;
            return;
        }

        std::vector<ActiveKeyframeAnimation> nextAnimations;
        collectKeyframeAnimations(
            *document.root,
            currentTimeSeconds,
            nextAnimations);
        keyframeAnimations = std::move(nextAnimations);
    }

    KeyframeAnimationSample sampleKeyframeAnimation(
        const ActiveKeyframeAnimation& animation,
        double currentTimeSeconds) const {
        KeyframeAnimationSample sample;
        const auto keyframesIt =
            document.keyframes.find(animation.definition.name);
        if (!animation.node ||
            keyframesIt == document.keyframes.end() ||
            animation.definition.durationSeconds <= 0.0f) {
            return sample;
        }

        const double sampleTimeSeconds =
            animation.pauseStartedSeconds.value_or(currentTimeSeconds);
        const float elapsed = static_cast<float>(
            sampleTimeSeconds -
            animation.startSeconds -
            animation.pausedSeconds);
        const float activeTime = elapsed - animation.definition.delaySeconds;
        const bool running =
            animation.definition.playState == AnimationPlayState::Running;

        float progress = 0.0f;
        size_t iterationIndex = 0;
        if (activeTime < 0.0f) {
            sample.needsFrame = running;
            if (!fillsBackwards(animation.definition.fillMode)) {
                return sample;
            }
        } else {
            const float duration = animation.definition.durationSeconds;
            const bool finite = animation.definition.iterationCount >= 0.0f;
            const float totalDuration =
                finite ? duration * animation.definition.iterationCount
                       : 0.0f;
            if (finite && activeTime >= totalDuration) {
                if (!fillsForwards(animation.definition.fillMode)) {
                    return sample;
                }

                const float completedIterations =
                    animation.definition.iterationCount;
                const float wholeIterations = std::floor(completedIterations);
                const float fractional =
                    completedIterations - wholeIterations;
                if (fractional <= 0.000001f &&
                    completedIterations > 0.0f) {
                    iterationIndex =
                        static_cast<size_t>(wholeIterations - 1.0f);
                    progress = 1.0f;
                } else {
                    iterationIndex = static_cast<size_t>(wholeIterations);
                    progress = fractional;
                }
            } else {
                sample.needsFrame = running;
                const float iteration = activeTime / duration;
                const float wholeIteration = std::floor(iteration);
                iterationIndex =
                    static_cast<size_t>(std::max(0.0f, wholeIteration));
                progress = iteration - wholeIteration;
            }
        }

        progress = directedAnimationProgress(
            progress,
            iterationIndex,
            animation.definition.direction);
        const KeyframesDefinition& keyframes = keyframesIt->second;
        if (hasBackgroundPositionFrames(keyframes)) {
            sample.position = evaluateBackgroundPositionKeyframes(
                keyframes,
                animation.node->style.backgroundPosition,
                animation.definition.timing,
                progress);
            sample.hasBackgroundPosition = true;
        }
        if (hasOpacityFrames(keyframes)) {
            sample.opacity = evaluateOpacityKeyframes(
                keyframes,
                animation.node->style.opacity,
                animation.definition.timing,
                progress);
            sample.hasOpacity = true;
        }
        if (hasTransformFrames(keyframes)) {
            sample.transform = evaluateTransformKeyframes(
                keyframes,
                animation.node->style.transform,
                animation.definition.timing,
                progress);
            sample.hasTransform = true;
        }
        sample.applies = true;
        return sample;
    }

    bool applyKeyframeAnimations(double currentTimeSeconds) {
        keyframeFramePending = false;
        bool changed = false;
        for (const ActiveKeyframeAnimation& animation : keyframeAnimations) {
            const KeyframeAnimationSample sample =
                sampleKeyframeAnimation(animation, currentTimeSeconds);
            keyframeFramePending =
                keyframeFramePending || sample.needsFrame;
            if (!sample.applies) {
                continue;
            }
            if (sample.hasBackgroundPosition) {
                writeAnimatedBackgroundPosition(*animation.node,
                                                sample.position);
            }
            if (sample.hasOpacity) {
                writeAnimatedOpacity(*animation.node, sample.opacity);
            }
            if (sample.hasTransform) {
                writeAnimatedTransform(*animation.node, sample.transform);
            }
            changed = true;
        }
        return changed;
    }

    void recomputeAndLayout() {
        const float viewportWidth = logicalWidth();
        const float viewportHeight = logicalHeight();
        const bool traceEnabled = perf::Trace::enabled();
        const auto traceStart = traceEnabled ? perf::Trace::now() : perf::Trace::Clock::time_point{};
        const auto styleStart = traceEnabled ? perf::Trace::now() : perf::Trace::Clock::time_point{};
        std::vector<StyleSnapshot> snapshots;
        if (document.root) {
            collectStyleSnapshots(*document.root, activeAnimations, snapshots);
            clearAnimatedStyleTree(*document.root);
        }
        recomputeStyles(document, options, viewportWidth, viewportHeight);
        startTransitions(snapshots);
        syncKeyframeAnimations(animationTimeSeconds);
        applyKeyframeAnimations(animationTimeSeconds);
        if (document.type == DocumentType::Page) {
            renderer.requestBitmapImages(document);
        }
        if (traceEnabled) {
            perf::Trace::write("skui", "style_recompute", width, height, perf::Trace::elapsedMs(styleStart));
        }
        const auto layoutStart = traceEnabled ? perf::Trace::now() : perf::Trace::Clock::time_point{};
        if (document.root) {
            applyAnimatedStyles(*document.root);
        }
        layoutEngine.layout(document, viewportWidth, viewportHeight);
        if (document.type == DocumentType::Page) {
            mediaController.sync(document);
            if (mediaController.consumeIntrinsicSizeChange()) {
                layoutEngine.layout(document, viewportWidth, viewportHeight);
            }
        }
        requestAnimationFrame();
        if (traceEnabled) {
            perf::Trace::write("skui", "layout", width, height, perf::Trace::elapsedMs(layoutStart));
            perf::Trace::write("skui", "recompute_layout_total", width, height, perf::Trace::elapsedMs(traceStart));
        }
    }

    bool consumeBitmapImageChanges() {
        if (!renderer.consumeImageDirty()) {
            return false;
        }
        if (document.type == DocumentType::Page &&
            renderer.syncBitmapImageIntrinsicSizes(document)) {
            recomputeAndLayout();
        }
        dirty = true;
        return true;
    }

    void startTransitions(const std::vector<StyleSnapshot>& snapshots) {
        if (!document.root) {
            activeAnimations.clear();
            return;
        }
        clearAnimationsForMissingNodes(activeAnimations, document);
        startTransitionsRecursive(*document.root, snapshots);
    }

    void startTransitionsRecursive(Node& node, const std::vector<StyleSnapshot>& snapshots) {
        const StyleSnapshot* snapshot = findStyleSnapshot(snapshots, &node);
        if (snapshot) {
            startHeightTransition(node, *snapshot);
            startOpacityTransition(node, *snapshot);
            startTransformTransition(node, *snapshot);
        }
        for (auto& child : node.children) {
            startTransitionsRecursive(*child, snapshots);
        }
    }

    void startHeightTransition(Node& node, const StyleSnapshot& snapshot) {
        const std::optional<Length>& nextHeight = node.style.height;
        if (sameOptionalLength(snapshot.targetHeight, nextHeight)) {
            if (snapshot.renderedHeight &&
                activeAnimationFor(activeAnimations,
                                   &node,
                                   TransitionProperty::Height)) {
                writeAnimatedHeight(node, *snapshot.renderedHeight);
            }
            return;
        }

        removeAnimationFor(activeAnimations, &node, TransitionProperty::Height);
        if (!canInterpolateLength(snapshot.renderedHeight, nextHeight)) {
            return;
        }

        std::optional<TransitionDefinition> transition =
            transitionFor(node.style, TransitionProperty::Height);
        if (!transition) {
            return;
        }

        ActiveAnimation animation;
        animation.node = &node;
        animation.property = TransitionProperty::Height;
        animation.fromHeight = *snapshot.renderedHeight;
        animation.toHeight = *nextHeight;
        animation.startSeconds = animationTimeSeconds;
        animation.durationSeconds = transition->durationSeconds;
        animation.delaySeconds = transition->delaySeconds;
        animation.easing = transition->easing;
        activeAnimations.push_back(animation);
        writeAnimatedHeight(node, animation.fromHeight);
    }

    void startOpacityTransition(Node& node, const StyleSnapshot& snapshot) {
        const float nextOpacity = node.style.opacity;
        if (nearlyEqual(snapshot.targetOpacity, nextOpacity)) {
            if (activeAnimationFor(activeAnimations,
                                   &node,
                                   TransitionProperty::Opacity)) {
                writeAnimatedOpacity(node, snapshot.renderedOpacity);
            }
            return;
        }

        removeAnimationFor(activeAnimations, &node, TransitionProperty::Opacity);
        std::optional<TransitionDefinition> transition =
            transitionFor(node.style, TransitionProperty::Opacity);
        if (!transition) {
            return;
        }

        ActiveAnimation animation;
        animation.node = &node;
        animation.property = TransitionProperty::Opacity;
        animation.fromOpacity = snapshot.renderedOpacity;
        animation.toOpacity = nextOpacity;
        animation.startSeconds = animationTimeSeconds;
        animation.durationSeconds = transition->durationSeconds;
        animation.delaySeconds = transition->delaySeconds;
        animation.easing = transition->easing;
        activeAnimations.push_back(animation);
        writeAnimatedOpacity(node, animation.fromOpacity);
    }

    void startTransformTransition(Node& node, const StyleSnapshot& snapshot) {
        const Transform nextTransform = node.style.transform;
        if (sameTransform(snapshot.targetTransform, nextTransform)) {
            if (activeAnimationFor(activeAnimations,
                                   &node,
                                   TransitionProperty::Transform)) {
                writeAnimatedTransform(node, snapshot.renderedTransform);
            }
            return;
        }

        removeAnimationFor(activeAnimations, &node, TransitionProperty::Transform);
        std::optional<TransitionDefinition> transition =
            transitionFor(node.style, TransitionProperty::Transform);
        if (!transition) {
            return;
        }

        ActiveAnimation animation;
        animation.node = &node;
        animation.property = TransitionProperty::Transform;
        animation.fromTransform = snapshot.renderedTransform;
        animation.toTransform = nextTransform;
        animation.startSeconds = animationTimeSeconds;
        animation.durationSeconds = transition->durationSeconds;
        animation.delaySeconds = transition->delaySeconds;
        animation.easing = transition->easing;
        activeAnimations.push_back(animation);
        writeAnimatedTransform(node, animation.fromTransform);
    }

    bool scrollNode(Node& node,
                    float dx,
                    float dy,
                    Node** scrolled = nullptr) {
        bool changed = false;
        if (dx != 0.0f && canScrollX(node)) {
            const float next =
                clampf(node.scrollX + dx, 0.0f, scrollMaxX(node));
            changed = next != node.scrollX || changed;
            node.scrollX = next;
        }
        if (dy != 0.0f && canScrollY(node)) {
            const float next =
                clampf(node.scrollY + dy, 0.0f, scrollMaxY(node));
            changed = next != node.scrollY || changed;
            node.scrollY = next;
        }
        if (changed && scrolled) {
            *scrolled = &node;
        }
        return changed;
    }

    bool scrollNearest(Node* leaf,
                       float dx,
                       float dy,
                       Node** scrolled = nullptr) {
        for (Node* current = leaf; current; current = current->parent) {
            if (scrollNode(*current, dx, dy, scrolled)) {
                return true;
            }
        }
        return false;
    }

    void finishProgrammaticScroll(const std::vector<Node*>& scrolledNodes) {
        if (scrolledNodes.empty()) {
            return;
        }

        dirty = true;
        if (!options.onElementEvent) {
            return;
        }

        std::vector<ElementEvent> events;
        events.reserve(scrolledNodes.size());
        const Event source;
        for (const Node* node : scrolledNodes) {
            events.push_back(makeElementEvent(
                ElementEventType::Scroll,
                *node,
                source,
                0.0f,
                0.0f));
        }
        for (const ElementEvent& event : events) {
            options.onElementEvent(event);
        }
    }

    void queueScrollToBottom(std::string_view id) {
        const auto existing = std::find(
            pendingBottomScrollIds.begin(), pendingBottomScrollIds.end(), id);
        if (existing == pendingBottomScrollIds.end()) {
            pendingBottomScrollIds.emplace_back(id);
        }
    }

    void applyPendingBottomScrolls() {
        std::vector<std::string> ids = std::move(pendingBottomScrollIds);
        pendingBottomScrollIds.clear();
        std::vector<Node*> scrolledNodes;
        scrolledNodes.reserve(ids.size());
        for (const std::string& id : ids) {
            Node* node = document.root ? findById(*document.root, id) : nullptr;
            if (node && allowsProgrammaticScrollY(*node) &&
                setNodeScrollOffset(*node, node->scrollX, scrollMaxY(*node))) {
                scrolledNodes.push_back(node);
            }
        }
        finishProgrammaticScroll(scrolledNodes);
    }

    void scrollElementIntoView(Node& target, std::vector<Node*>& scrolledNodes) {
        for (Node* ancestor = target.parent; ancestor; ancestor = ancestor->parent) {
            if (!isProgrammaticScrollContainer(*ancestor)) {
                continue;
            }

            const float targetLeft = visualX(target);
            const float targetTop = visualY(target);
            const float viewportLeft = visualX(*ancestor);
            const float viewportTop = visualY(*ancestor);
            const float deltaX = allowsProgrammaticScrollX(*ancestor)
                                     ? nearestVisibilityDelta(
                                           targetLeft,
                                           targetLeft + target.layout.w,
                                           viewportLeft,
                                           viewportLeft + scrollViewportWidth(*ancestor))
                                     : 0.0f;
            const float deltaY = allowsProgrammaticScrollY(*ancestor)
                                     ? nearestVisibilityDelta(
                                           targetTop,
                                           targetTop + target.layout.h,
                                           viewportTop,
                                           viewportTop + scrollViewportHeight(*ancestor))
                                     : 0.0f;
            if (setNodeScrollOffset(
                    *ancestor,
                    ancestor->scrollX + deltaX,
                    ancestor->scrollY + deltaY)) {
                scrolledNodes.push_back(ancestor);
            }
        }
    }

    bool advanceAnimations() {
        if ((activeAnimations.empty() && keyframeAnimations.empty()) ||
            !document.root) {
            return false;
        }

        const float viewportWidth = logicalWidth();
        const float viewportHeight = logicalHeight();
        recomputeStyles(document, options, viewportWidth, viewportHeight);
        clearAnimatedStyleTree(*document.root);
        clearAnimationsForMissingNodes(activeAnimations, document);

        bool changed = false;
        bool layoutChanged = false;
        for (ActiveAnimation& animation : activeAnimations) {
            const float elapsed = static_cast<float>(
                                      animationTimeSeconds -
                                      animation.startSeconds) -
                                  animation.delaySeconds;
            const float progress =
                animation.durationSeconds <= 0.0f
                    ? 1.0f
                    : clampf(elapsed / animation.durationSeconds, 0.0f, 1.0f);
            const float eased = easingValue(animation.easing, progress);
            if (animation.property == TransitionProperty::Height) {
                writeAnimatedHeight(
                    *animation.node,
                    mixLength(animation.fromHeight,
                              animation.toHeight,
                              eased));
                layoutChanged = true;
            } else if (animation.property == TransitionProperty::Opacity) {
                writeAnimatedOpacity(
                    *animation.node,
                    mix(animation.fromOpacity, animation.toOpacity, eased));
            } else if (animation.property == TransitionProperty::Transform) {
                writeAnimatedTransform(
                    *animation.node,
                    mixTransform(animation.fromTransform,
                                 animation.toTransform,
                                 eased));
            }
            changed = true;
        }

        activeAnimations.erase(
            std::remove_if(
                activeAnimations.begin(),
                activeAnimations.end(),
                [this](const ActiveAnimation& animation) {
                    return animationTimeSeconds -
                               animation.startSeconds >=
                           static_cast<double>(
                               animation.delaySeconds +
                               animation.durationSeconds);
                }),
            activeAnimations.end());
        changed = applyKeyframeAnimations(animationTimeSeconds) || changed;
        applyAnimatedStyles(*document.root);
        if (layoutChanged) {
            layoutEngine.layout(document, viewportWidth, viewportHeight);
        }
        if (hasPendingAnimationFrame()) {
            requestAnimationFrame();
        }
        dirty = changed || dirty;
        return changed;
    }

    bool hasPendingAnimationFrame() const {
        return !activeAnimations.empty() || keyframeFramePending;
    }

    void requestAnimationFrame() const {
        if (hasPendingAnimationFrame() && options.requestRedraw) {
            options.requestRedraw();
        }
    }

    void requestLayout() {
        dirty = true;
        layoutPending = true;
        if (updateDepth == 0) {
            flushLayout();
        }
    }

    void flushLayout() {
        if (!layoutPending && pendingBottomScrollIds.empty()) {
            return;
        }
        const bool shouldLayout = layoutPending;
        layoutPending = false;
        if (hasDocument && shouldLayout) {
            recomputeAndLayout();
        }
        applyPendingBottomScrolls();
        dirty = true;
    }

    struct OrderedContentEditableSelection {
        std::vector<Node*> nodes;
        size_t startNodeIndex = 0;
        size_t endNodeIndex = 0;
        size_t startOffset = 0;
        size_t endOffset = 0;
    };

    std::vector<Node*> contentEditableTextNodes(Node& host) const {
        std::vector<Node*> nodes;
        const auto visit = [&](const auto& self, Node& node) -> void {
            if (&node != &host && !isContentEditable(node)) {
                return;
            }
            if (isContentEditableTextNode(node)) {
                nodes.push_back(&node);
                return;
            }
            for (auto& child : node.children) {
                self(self, *child);
            }
        };
        visit(visit, host);
        return nodes;
    }

    std::vector<Node*> contentEditableSelectionUnits(Node& host) const {
        std::vector<Node*> units;
        const auto visit = [&](const auto& self, Node& node) -> void {
            if (&node != &host && !isContentEditable(node)) {
                units.push_back(&node);
                return;
            }
            if (isContentEditableTextNode(node)) {
                units.push_back(&node);
                return;
            }
            for (auto& child : node.children) {
                self(self, *child);
            }
        };
        visit(visit, host);
        return units;
    }

    bool clearContentEditableAtomicSelection(Node& host) {
        bool changed = false;
        for (Node* unit : contentEditableSelectionUnits(host)) {
            if (isContentEditableTextNode(*unit) ||
                !unit->atomicSelectionSelected) {
                continue;
            }
            unit->atomicSelectionSelected = false;
            changed = true;
        }
        return changed;
    }

    bool updateContentEditableAtomicUnitSelection(
        Node& host,
        Node* anchorUnit,
        Node* focusUnit) {
        std::vector<Node*> units = contentEditableSelectionUnits(host);
        const auto anchor = std::find(
            units.begin(), units.end(), anchorUnit);
        const auto focus = std::find(
            units.begin(), units.end(), focusUnit);
        bool changed = clearContentEditableAtomicSelection(host);
        contentEditableAtomicSelectionHost = nullptr;
        if (anchor == units.end() || focus == units.end()) {
            return changed;
        }
        const auto start = std::min(anchor, focus);
        const auto end = std::max(anchor, focus);
        bool selectedAtomic = false;
        for (auto unit = start; unit <= end; ++unit) {
            if (isContentEditableTextNode(**unit) ||
                (*unit)->atomicSelectionSelected) {
                continue;
            }
            (*unit)->atomicSelectionSelected = true;
            selectedAtomic = true;
            changed = true;
        }
        if (selectedAtomic) {
            contentEditableAtomicSelectionHost = &host;
        }
        return changed;
    }

    bool updateContentEditableAtomicSelection(
        Node& host,
        Node& anchorNode,
        Node& focusNode,
        Node* anchorAtomic = nullptr,
        Node* focusAtomic = nullptr) {
        return updateContentEditableAtomicUnitSelection(
            host,
            anchorAtomic ? anchorAtomic : &anchorNode,
            focusAtomic ? focusAtomic : &focusNode);
    }

    bool hasCrossContentEditableSelection() const {
        return contentEditableSelectionAnchor != nullptr &&
               contentEditableSelectionFocus != nullptr &&
               contentEditableSelectionAnchor !=
                   contentEditableSelectionFocus;
    }

    std::optional<OrderedContentEditableSelection>
    orderedContentEditableSelection() const {
        if (!hasCrossContentEditableSelection()) {
            return std::nullopt;
        }
        Node* host = contentEditableEditingHost(
            contentEditableSelectionAnchor);
        if (!host || contentEditableEditingHost(
                         contentEditableSelectionFocus) != host) {
            return std::nullopt;
        }

        OrderedContentEditableSelection selection;
        selection.nodes = contentEditableTextNodes(*host);
        const auto anchor = std::find(
            selection.nodes.begin(),
            selection.nodes.end(),
            contentEditableSelectionAnchor);
        const auto focus = std::find(
            selection.nodes.begin(),
            selection.nodes.end(),
            contentEditableSelectionFocus);
        if (anchor == selection.nodes.end() ||
            focus == selection.nodes.end()) {
            return std::nullopt;
        }

        const size_t anchorIndex = static_cast<size_t>(
            std::distance(selection.nodes.begin(), anchor));
        const size_t focusIndex = static_cast<size_t>(
            std::distance(selection.nodes.begin(), focus));
        if (anchorIndex < focusIndex) {
            selection.startNodeIndex = anchorIndex;
            selection.endNodeIndex = focusIndex;
            selection.startOffset = contentEditableSelectionAnchorOffset;
            selection.endOffset = contentEditableSelectionFocusOffset;
        } else {
            selection.startNodeIndex = focusIndex;
            selection.endNodeIndex = anchorIndex;
            selection.startOffset = contentEditableSelectionFocusOffset;
            selection.endOffset = contentEditableSelectionAnchorOffset;
        }
        selection.startOffset = clampUtf8Index(
            selection.nodes[selection.startNodeIndex]->value,
            selection.startOffset);
        selection.endOffset = clampUtf8Index(
            selection.nodes[selection.endNodeIndex]->value,
            selection.endOffset);
        return selection;
    }

    bool clearCrossContentEditableSelection() {
        bool changed = false;
        Node* host = contentEditableEditingHost(
            contentEditableSelectionAnchor);
        if (!host) {
            host = contentEditableAtomicSelectionHost;
        }
        if (host) {
            changed = clearContentEditableAtomicSelection(*host) || changed;
        }
        contentEditableAtomicSelectionHost = nullptr;
        if (!hasCrossContentEditableSelection()) {
            contentEditableSelectionAnchor = nullptr;
            contentEditableSelectionFocus = nullptr;
            contentEditableSelectionAnchorOffset = 0;
            contentEditableSelectionFocusOffset = 0;
            return changed;
        }

        if (host) {
            for (Node* node : contentEditableTextNodes(*host)) {
                changed = clearInputSelection(*node) || changed;
            }
        }
        contentEditableSelectionAnchor = nullptr;
        contentEditableSelectionFocus = nullptr;
        contentEditableSelectionAnchorOffset = 0;
        contentEditableSelectionFocusOffset = 0;
        return changed;
    }

    bool setFocusedNode(Node* next) {
        const bool selectionChanged =
            clearCrossContentEditableSelection();
        if (focusedNode == next) {
            return selectionChanged;
        }
        if (focusedNode) {
            if (isEditableNode(focusedNode)) {
                if (!focusedNode->compositionText.empty()) {
                    focusedNode->compositionText.clear();
                    markTextChanged(*focusedNode);
                }
                clearInputSelection(*focusedNode);
                focusedNode->editingFocused = false;
            }
            if (Node* host = contentEditableEditingHost(focusedNode)) {
                host->focused = false;
            } else {
                focusedNode->focused = false;
            }
        }
        focusedNode = next;
        if (focusedNode) {
            focusedNode->editingFocused = isEditableNode(focusedNode);
            if (Node* host = contentEditableEditingHost(focusedNode)) {
                host->focused = true;
            } else {
                focusedNode->focused = true;
            }
            if (isEditableNode(focusedNode)) {
                focusedNode->cursorIndex = focusedNode->value.size();
                clampInputCursor(*focusedNode);
                clearInputSelection(*focusedNode);
            }
        }
        return true;
    }

    bool closeOpenSelect() {
        if (!openSelect) {
            return false;
        }
        openSelect->selectOpen = false;
        openSelect->highlightedOptionIndex =
            openSelect->selectedOptionIndex;
        openSelect = nullptr;
        return true;
    }

    bool openSelectControl(Node& select) {
        bool changed = false;
        if (openSelect && openSelect != &select) {
            changed = closeOpenSelect() || changed;
        }
        if (!select.selectOpen) {
            select.selectOpen = true;
            select.highlightedOptionIndex = select.selectedOptionIndex;
            constexpr size_t kDefaultVisibleOptions = 8;
            if (select.highlightedOptionIndex &&
                *select.highlightedOptionIndex >= kDefaultVisibleOptions) {
                select.selectPopupFirstOption =
                    *select.highlightedOptionIndex -
                    kDefaultVisibleOptions + 1;
            }
            openSelect = &select;
            changed = true;
        }
        return changed;
    }

    bool setContentEditableSelection(Node& anchorNode,
                                     size_t anchorOffset,
                                     Node& focusNode,
                                     size_t focusOffset) {
        Node* host = contentEditableEditingHost(&anchorNode);
        if (!host || contentEditableEditingHost(&focusNode) != host) {
            return false;
        }
        anchorOffset = clampUtf8Index(anchorNode.value, anchorOffset);
        focusOffset = clampUtf8Index(focusNode.value, focusOffset);
        if (&anchorNode == &focusNode) {
            bool changed = clearCrossContentEditableSelection();
            changed = setFocusedNode(&focusNode) || changed;
            return setInputSelection(
                       focusNode, anchorOffset, focusOffset) ||
                   changed;
        }

        std::vector<Node*> nodes = contentEditableTextNodes(*host);
        const auto anchor = std::find(
            nodes.begin(), nodes.end(), &anchorNode);
        const auto focus = std::find(
            nodes.begin(), nodes.end(), &focusNode);
        if (anchor == nodes.end() || focus == nodes.end()) {
            return false;
        }

        bool changed = clearCrossContentEditableSelection();
        changed = setFocusedNode(&focusNode) || changed;
        for (Node* node : nodes) {
            changed = clearInputSelection(*node) || changed;
        }

        contentEditableSelectionAnchor = &anchorNode;
        contentEditableSelectionAnchorOffset = anchorOffset;
        contentEditableSelectionFocus = &focusNode;
        contentEditableSelectionFocusOffset = focusOffset;

        const size_t anchorIndex = static_cast<size_t>(
            std::distance(nodes.begin(), anchor));
        const size_t focusIndex = static_cast<size_t>(
            std::distance(nodes.begin(), focus));
        const size_t startIndex = std::min(anchorIndex, focusIndex);
        const size_t endIndex = std::max(anchorIndex, focusIndex);
        const size_t startOffset = anchorIndex < focusIndex
            ? anchorOffset
            : focusOffset;
        const size_t endOffset = anchorIndex < focusIndex
            ? focusOffset
            : anchorOffset;
        for (size_t index = startIndex; index <= endIndex; ++index) {
            Node& node = *nodes[index];
            node.selectionStart = index == startIndex
                ? startOffset
                : 0;
            node.selectionEnd = index == endIndex
                ? endOffset
                : node.value.size();
            node.selectionAnchor = node.selectionStart;
            node.cursorIndex = node.selectionEnd;
            changed = true;
        }
        anchorNode.selectionAnchor = anchorOffset;
        focusNode.cursorIndex = focusOffset;
        changed = updateContentEditableAtomicSelection(
                      *host, anchorNode, focusNode) ||
                  changed;
        return changed;
    }

    bool setEditingSelection(Node& anchorNode,
                             size_t anchorOffset,
                             Node& focusNode,
                             size_t focusOffset) {
        if (&anchorNode == &focusNode &&
            !contentEditableEditingHost(&anchorNode)) {
            bool changed = setFocusedNode(&focusNode);
            return setInputSelection(
                       focusNode, anchorOffset, focusOffset) ||
                   changed;
        }
        return setContentEditableSelection(
            anchorNode, anchorOffset, focusNode, focusOffset);
    }

    std::string selectedContentEditableText() const {
        const std::optional<OrderedContentEditableSelection> selection =
            orderedContentEditableSelection();
        if (!selection.has_value()) {
            return {};
        }

        std::string text;
        for (size_t index = selection->startNodeIndex;
             index <= selection->endNodeIndex;
             ++index) {
            const Node& node = *selection->nodes[index];
            if (index > selection->startNodeIndex &&
                node.contentEditableFlowPosition ==
                    ContentEditableFlowPosition::ParagraphStart) {
                text += '\n';
            }
            const size_t start = index == selection->startNodeIndex
                ? selection->startOffset
                : 0;
            const size_t end = index == selection->endNodeIndex
                ? selection->endOffset
                : node.value.size();
            if (start < end) {
                text.append(node.value, start, end - start);
            }
        }
        return text;
    }

    ClipboardContent selectedContentEditableClipboardContent() const {
        Node* host = contentEditableEditingHost(
            contentEditableSelectionAnchor);
        if (!host) {
            host = contentEditableAtomicSelectionHost;
        }
        if (!host) {
            return {};
        }

        ClipboardContent content;
        bool hasSelectedUnit = false;
        for (Node* unit : contentEditableSelectionUnits(*host)) {
            if (isContentEditableTextNode(*unit)) {
                const size_t start = std::min(
                    unit->selectionStart, unit->value.size());
                const size_t end = std::min(
                    unit->selectionEnd, unit->value.size());
                if (start >= end) {
                    continue;
                }
                if (hasSelectedUnit &&
                    unit->contentEditableFlowPosition ==
                        ContentEditableFlowPosition::ParagraphStart) {
                    appendClipboardItem(
                        content,
                        {ClipboardItemType::Text, "\n", {}});
                }
                appendClipboardItem(
                    content,
                    {ClipboardItemType::Text,
                     unit->value.substr(start, end - start),
                     {}});
                hasSelectedUnit = true;
                continue;
            }
            if (!unit->atomicSelectionSelected) {
                continue;
            }
            if (std::optional<ClipboardItem> item =
                    clipboardItemFromAtomicNode(*unit)) {
                appendClipboardItem(content, std::move(item.value()));
                hasSelectedUnit = true;
            }
        }
        return content;
    }

    void writeClipboardContent(const ClipboardContent& content) const {
        if (options.writeClipboardContent) {
            options.writeClipboardContent(content);
        } else if (options.writeClipboardText && !content.text.empty()) {
            options.writeClipboardText(content.text);
        }
    }

    bool selectAllContentEditable(Node& node) {
        Node* host = contentEditableEditingHost(&node);
        if (!host) {
            return false;
        }
        std::vector<Node*> nodes = contentEditableTextNodes(*host);
        if (nodes.empty()) {
            return false;
        }
        return setContentEditableSelection(
            *nodes.front(), 0, *nodes.back(), nodes.back()->value.size());
    }

    bool collapseCrossContentEditableSelection(bool toEnd) {
        const std::optional<OrderedContentEditableSelection> selection =
            orderedContentEditableSelection();
        if (!selection.has_value()) {
            return false;
        }
        Node* target = selection->nodes[
            toEnd ? selection->endNodeIndex : selection->startNodeIndex];
        const size_t offset = toEnd
            ? selection->endOffset
            : selection->startOffset;
        bool changed = clearCrossContentEditableSelection();
        changed = setFocusedNode(target) || changed;
        return setInputCursor(*target, offset) || changed;
    }

    bool eraseCrossContentEditableSelection() {
        const std::optional<OrderedContentEditableSelection> selection =
            orderedContentEditableSelection();
        if (!selection.has_value()) {
            return false;
        }
        Node* startNode =
            selection->nodes[selection->startNodeIndex];
        Node* endNode = selection->nodes[selection->endNodeIndex];
        if (!startNode->parent || startNode->parent != endNode->parent) {
            return false;
        }
        Node* parent = startNode->parent;
        const std::optional<size_t> startChildIndex =
            childIndex(*parent, *startNode);
        const std::optional<size_t> endChildIndex =
            childIndex(*parent, *endNode);
        if (!startChildIndex || !endChildIndex ||
            *startChildIndex >= *endChildIndex) {
            return false;
        }

        const std::string suffix =
            endNode->value.substr(selection->endOffset);
        clearCrossContentEditableSelection();
        setFocusedNode(startNode);
        pushInputUndo(*startNode);
        startNode->value.resize(selection->startOffset);
        startNode->value += suffix;
        markTextChanged(*startNode);

        size_t remainingEndIndex = *endChildIndex;
        while (remainingEndIndex > *startChildIndex) {
            Node& removed =
                *parent->children[*startChildIndex + 1];
            clearReferencesTo(removed);
            parent->children.erase(
                parent->children.begin() +
                static_cast<ptrdiff_t>(*startChildIndex + 1));
            --remainingEndIndex;
        }
        setInputCursor(*startNode, selection->startOffset);
        finishDocumentMutation();
        return true;
    }

    static float visualX(const Node& node) {
        float x = node.layout.x;
        for (const Node* current = node.parent; current; current = current->parent) {
            x -= current->scrollX;
        }
        return x;
    }

    static float visualY(const Node& node) {
        float y = node.layout.y;
        for (const Node* current = node.parent; current; current = current->parent) {
            y -= current->scrollY;
        }
        return y;
    }

    size_t inputIndexAtX(const Node& input, float x) {
        const float textStart = renderer.textStartX(input, input.value) - input.layout.x + visualX(input);
        return renderer.textIndexAtOffset(input.value, input.style, x - textStart);
    }

    SkiaRenderer::TextHitResult selectableHitAtPoint(const Node& node,
                                                     float x,
                                                     float y) {
        const std::string& value = selectableTextValue(node);
        const float layoutX = x - visualX(node) + node.layout.x;
        const float layoutY = y - visualY(node) + node.layout.y;
        return renderer.textHitAtPoint(node, value, layoutX, layoutY);
    }

    size_t selectableIndexAtPoint(const Node& node, float x, float y) {
        return selectableHitAtPoint(node, x, y).index;
    }

    size_t editableIndexAtPoint(const Node& input, float x, float y) {
        // 图文文档的段落可能自动折行，命中必须复用绘制时的分行和滚动坐标。
        if (isContentEditableTextNode(input)) {
            return selectableIndexAtPoint(input, x, y);
        }
        if (!isTextareaNode(&input)) {
            return inputIndexAtX(input, x);
        }
        const std::vector<TextLine>& lines = editableLinesFor(input);
        if (lines.empty()) {
            return 0;
        }
        const float lineHeight = editableLineHeight(input);
        const float contentX = visualX(input) + input.resolvedPadding.left;
        const float contentY = visualY(input) + input.resolvedPadding.top;
        const float relativeY = std::max(0.0f, y - contentY + input.scrollY);
        const size_t lineIndex = std::min(lines.size() - 1,
                                          static_cast<size_t>(relativeY / std::max(1.0f, lineHeight)));
        const TextLine line = lines[lineIndex];
        const std::string_view text(input.value.data() + line.start, line.end - line.start);
        const float offset = x - contentX + input.scrollX;
        return line.start + renderer.textIndexAtOffset(text, input.style, offset);
    }

    const std::vector<TextLine>& editableLinesFor(const Node& input) {
        EditableLineCacheEntry& entry = editableLineCache[&input];
        if (entry.revision == input.textRevision && entry.size == input.value.size() &&
            !entry.lines.empty()) {
            return entry.lines;
        }

        entry.revision = input.textRevision;
        entry.size = input.value.size();
        buildEditableLines(input.value, entry.lines);
        return entry.lines;
    }

    Node* editingTargetAtPoint(Node* hit, float x, float y) {
        if (Node* target = inputTarget(hit)) {
            return target;
        }
        Node* host = contentEditableHostAround(hit);
        if (!host) {
            return nullptr;
        }

        Node* closest = nullptr;
        float closestVerticalDistance =
            std::numeric_limits<float>::max();
        float closestHorizontalDistance =
            std::numeric_limits<float>::max();
        const auto visit = [&](const auto& self, Node& node) -> void {
            if (&node != hit && !isContentEditable(node)) {
                return;
            }
            if (isContentEditableTextNode(node)) {
                const float left = visualX(node);
                const float top = visualY(node);
                const float right = left + node.layout.w;
                const float bottom = top + node.layout.h;
                const float horizontalDistance = x < left
                    ? left - x
                    : (x > right ? x - right : 0.0f);
                const float verticalDistance = y < top
                    ? top - y
                    : (y > bottom ? y - bottom : 0.0f);
                if (verticalDistance < closestVerticalDistance - 0.5f ||
                    (std::abs(verticalDistance -
                              closestVerticalDistance) <= 0.5f &&
                     horizontalDistance < closestHorizontalDistance)) {
                    closest = &node;
                    closestVerticalDistance = verticalDistance;
                    closestHorizontalDistance = horizontalDistance;
                }
                return;
            }
            for (auto& child : node.children) {
                self(self, *child);
            }
        };
        visit(visit, *host);
        return closest;
    }

    std::string nextContentEditableNodeId(const Node& host) {
        std::string prefix = host.id.empty()
            ? "skui-contenteditable-paragraph"
            : host.id + "-paragraph";
        std::string candidate;
        do {
            candidate = prefix + "-" +
                        std::to_string(++contentEditableNodeSerial);
        } while (document.root && findById(*document.root, candidate));
        return candidate;
    }

    enum class ContentEditableSplitMode {
        NewParagraph,
        InlineInsertion
    };

    std::unique_ptr<Node> makeTrailingTextNode(
        const Node& source,
        Node& host,
        std::string value,
        ContentEditableFlowPosition flowPosition) {
        auto trailing = std::make_unique<Node>();
        trailing->tag = source.tag;
        trailing->id = nextContentEditableNodeId(host);
        trailing->classes = source.classes;
        trailing->attributes = source.attributes;
        trailing->attributes["id"] = trailing->id;
        trailing->inlineStyle = source.inlineStyle;
        trailing->inlineImportantStyle = source.inlineImportantStyle;
        trailing->presentationStyle = source.presentationStyle;
        trailing->value = std::move(value);
        trailing->parent = source.parent;
        trailing->contentEditableFlowPosition = flowPosition;
        syncContentEditablePlaceholder(*trailing);
        return trailing;
    }

    bool splitContentEditableTextNode(
        Node& node,
        ContentEditableSplitMode splitMode,
        std::vector<std::unique_ptr<Node>> insertedNodes = {}) {
        Node* host = contentEditableEditingHost(&node);
        if (!host || !node.parent || host == &node) {
            return false;
        }
        Node* parent = node.parent;
        const std::optional<size_t> index = childIndex(*parent, node);
        if (!index) {
            return false;
        }

        if (!eraseInputSelection(node)) {
            pushInputUndo(node);
        }
        const size_t cursor = std::min(node.cursorIndex, node.value.size());
        std::string trailingValue = node.value.substr(cursor);
        node.value.erase(cursor);
        setInputCursor(node, node.value.size());
        markTextChanged(node);

        const ContentEditableFlowPosition trailingFlowPosition =
            splitMode == ContentEditableSplitMode::InlineInsertion
            ? ContentEditableFlowPosition::InlineContinuation
            : ContentEditableFlowPosition::ParagraphStart;
        std::unique_ptr<Node> trailing = makeTrailingTextNode(
            node,
            *host,
            std::move(trailingValue),
            trailingFlowPosition);
        Node* trailingPointer = trailing.get();
        auto position = parent->children.begin() +
                        static_cast<ptrdiff_t>(*index + 1);
        for (auto& inserted : insertedNodes) {
            rebindParents(*inserted, parent);
            inserted->contentEditableFlowPosition =
                ContentEditableFlowPosition::InlineContinuation;
            prepareContentEditableTree(*inserted);
            position = parent->children.insert(position, std::move(inserted));
            ++position;
        }
        parent->children.insert(position, std::move(trailing));

        setFocusedNode(trailingPointer);
        setInputCursor(*trailingPointer, 0);
        finishDocumentMutation();
        return true;
    }

    bool normalizeInlineContentEditableRemoval(Node& parent,
                                                size_t removalIndex) {
        if (!usesInlineContentEditableFlow(parent) ||
            removalIndex == 0 ||
            removalIndex >= parent.children.size()) {
            if (usesInlineContentEditableFlow(parent) &&
                removalIndex == 0 && !parent.children.empty() &&
                isContentEditableTextNode(*parent.children.front())) {
                parent.children.front()->contentEditableFlowPosition =
                    ContentEditableFlowPosition::ParagraphStart;
            }
            return false;
        }

        Node* previous = parent.children[removalIndex - 1].get();
        Node* next = parent.children[removalIndex].get();
        if (!isContentEditableTextNode(*previous) ||
            !isContentEditableTextNode(*next) ||
            next->contentEditableFlowPosition !=
                ContentEditableFlowPosition::InlineContinuation ||
            contentEditableEditingHost(previous) !=
                contentEditableEditingHost(next)) {
            return false;
        }

        pushInputUndo(*previous);
        const size_t joinOffset = previous->value.size();
        previous->value += next->value;
        markTextChanged(*previous);
        if (focusedNode == next) {
            previous->editingFocused = true;
            next->editingFocused = false;
            focusedNode = previous;
            previous->cursorIndex = joinOffset + next->cursorIndex;
            previous->selectionAnchor =
                joinOffset + next->selectionAnchor;
            previous->selectionStart = joinOffset + next->selectionStart;
            previous->selectionEnd = joinOffset + next->selectionEnd;
            clampInputCursor(*previous);
        }
        if (selectingInput == next) {
            selectingInput = previous;
        }
        clearReferencesTo(*next);
        parent.children.erase(
            parent.children.begin() +
            static_cast<ptrdiff_t>(removalIndex));
        return true;
    }

    bool erasePreviousContentEditableUnit(Node& node) {
        Node* host = contentEditableEditingHost(&node);
        if (!host || hasInputSelection(node) || node.cursorIndex != 0 ||
            !node.parent) {
            return false;
        }
        Node* parent = node.parent;
        const std::optional<size_t> index = childIndex(*parent, node);
        if (!index || *index == 0) {
            return false;
        }
        Node* previous = parent->children[*index - 1].get();
        if (!isContentEditable(*previous)) {
            clearReferencesTo(*previous);
            parent->children.erase(
                parent->children.begin() + static_cast<ptrdiff_t>(*index - 1));
            (void)normalizeInlineContentEditableRemoval(
                *parent, *index - 1);
            finishDocumentMutation();
            return true;
        }
        if (!isContentEditableTextNode(*previous) ||
            contentEditableEditingHost(previous) != host) {
            return false;
        }

        pushInputUndo(*previous);
        const size_t joinOffset = previous->value.size();
        previous->value += node.value;
        markTextChanged(*previous);
        setFocusedNode(previous);
        setInputCursor(*previous, joinOffset);
        clearReferencesTo(node);
        parent->children.erase(
            parent->children.begin() + static_cast<ptrdiff_t>(*index));
        finishDocumentMutation();
        return true;
    }

    bool eraseNextContentEditableUnit(Node& node) {
        Node* host = contentEditableEditingHost(&node);
        if (!host || hasInputSelection(node) ||
            node.cursorIndex != node.value.size() || !node.parent) {
            return false;
        }
        Node* parent = node.parent;
        const std::optional<size_t> index = childIndex(*parent, node);
        if (!index || *index + 1 >= parent->children.size()) {
            return false;
        }
        Node* next = parent->children[*index + 1].get();
        if (!isContentEditable(*next)) {
            clearReferencesTo(*next);
            parent->children.erase(
                parent->children.begin() + static_cast<ptrdiff_t>(*index + 1));
            (void)normalizeInlineContentEditableRemoval(
                *parent, *index + 1);
            finishDocumentMutation();
            return true;
        }
        if (!isContentEditableTextNode(*next) ||
            contentEditableEditingHost(next) != host) {
            return false;
        }

        pushInputUndo(node);
        node.value += next->value;
        markTextChanged(node);
        clearReferencesTo(*next);
        parent->children.erase(
            parent->children.begin() + static_cast<ptrdiff_t>(*index + 1));
        finishDocumentMutation();
        return true;
    }

    bool moveAcrossContentEditableBoundary(Node& node, bool forward) {
        Node* host = contentEditableEditingHost(&node);
        if (!host || !node.parent || hasInputSelection(node)) {
            return false;
        }
        if ((!forward && node.cursorIndex != 0) ||
            (forward && node.cursorIndex != node.value.size())) {
            return false;
        }
        Node* parent = node.parent;
        const std::optional<size_t> index = childIndex(*parent, node);
        if (!index) {
            return false;
        }
        ptrdiff_t candidate = static_cast<ptrdiff_t>(*index) +
                              (forward ? 1 : -1);
        const ptrdiff_t end = static_cast<ptrdiff_t>(parent->children.size());
        while (candidate >= 0 && candidate < end) {
            Node* sibling = parent->children[static_cast<size_t>(candidate)].get();
            if (isContentEditableTextNode(*sibling) &&
                contentEditableEditingHost(sibling) == host) {
                setFocusedNode(sibling);
                setInputCursor(*sibling, forward ? 0 : sibling->value.size());
                return true;
            }
            candidate += forward ? 1 : -1;
        }
        return false;
    }

    bool moveVertically(Node& node, bool forward) {
        const size_t cursor = clampUtf8Index(node.value, node.cursorIndex);
        const size_t lineStart = currentLineStart(node.value, cursor);
        const size_t lineEnd = currentLineEnd(node.value, cursor);
        const size_t column =
            utf8ColumnAtIndex(node.value, lineStart, cursor);
        if (!forward && lineStart > 0) {
            const size_t previousLineEnd = lineStart - 1;
            const size_t previousLineStart =
                currentLineStart(node.value, previousLineEnd);
            return setInputCursor(
                node,
                utf8IndexAtColumn(node.value,
                                  previousLineStart,
                                  previousLineEnd,
                                  column));
        }
        if (forward && lineEnd < node.value.size()) {
            const size_t nextLineStart = lineEnd + 1;
            const size_t nextLineEnd =
                currentLineEnd(node.value, nextLineStart);
            return setInputCursor(
                node,
                utf8IndexAtColumn(node.value,
                                  nextLineStart,
                                  nextLineEnd,
                                  column));
        }

        Node* host = contentEditableEditingHost(&node);
        if (!host || !node.parent) {
            return false;
        }
        const float currentY =
            visualY(node) + node.resolvedPadding.top;
        Node* target = nullptr;
        float targetDistance = std::numeric_limits<float>::max();
        for (const std::unique_ptr<Node>& child : node.parent->children) {
            Node* candidate = child.get();
            if (candidate == &node ||
                !isContentEditableTextNode(*candidate) ||
                contentEditableEditingHost(candidate) != host) {
                continue;
            }
            const float candidateY =
                visualY(*candidate) + candidate->resolvedPadding.top;
            const float delta = candidateY - currentY;
            if ((!forward && delta >= -0.5f) ||
                (forward && delta <= 0.5f)) {
                continue;
            }
            const float distance = std::abs(delta);
            if (distance < targetDistance) {
                target = candidate;
                targetDistance = distance;
            }
        }
        if (!target) {
            return false;
        }
        bool changed = setFocusedNode(target);
        changed = setInputCursor(
                      *target,
                      utf8IndexAtColumn(target->value,
                                        0,
                                        target->value.size(),
                                        column)) ||
                  changed;
        return changed;
    }

    bool loadFragment(std::string_view html,
                      std::vector<std::unique_ptr<Node>>& nodes,
                      std::vector<StyleRule>& rules) {
        std::string error;
        if (!parser.loadFragment(
                html, document.basePath, document.type, nodes, rules, error)) {
            lastError = std::move(error);
            return false;
        }
        if (nodes.empty() && rules.empty()) {
            lastError = "HTML fragment did not contain elements";
            return false;
        }
        return true;
    }

    bool hasLayoutPageIdConflict(
        const std::vector<std::unique_ptr<Node>>& nodes) const {
        if (document.type != DocumentType::Layout || !document.root) {
            return false;
        }
        return std::ranges::any_of(
            nodes,
            [this](const std::unique_ptr<Node>& node) {
                return hasConflictingLayoutPageId(*node, *document.root);
            });
    }

    void appendStyleRules(std::vector<StyleRule> rules) {
        unsigned nextOrder = 0;
        for (const StyleRule& rule : document.rules) {
            nextOrder = std::max(nextOrder, rule.order + 1);
        }
        for (StyleRule& rule : rules) {
            rule.order += nextOrder;
            document.rules.push_back(std::move(rule));
        }
    }

    void clearReferencesTo(const Node& subtree) {
        clearAnimationsForNode(activeAnimations, const_cast<Node*>(&subtree));
        clearKeyframeAnimationsForNode(keyframeAnimations,
                                       const_cast<Node*>(&subtree));
        if (containsNode(subtree, contentEditableSelectionAnchor) ||
            containsNode(subtree, contentEditableSelectionFocus) ||
            containsNode(subtree, contentEditableAtomicSelectionHost)) {
            clearCrossContentEditableSelection();
        }
        if (containsNode(subtree, focusedNode)) {
            setFocusedNode(nullptr);
        }
        if (containsNode(subtree, openSelect)) {
            closeOpenSelect();
        }
        if (containsNode(subtree, hoveredLeaf)) {
            hoveredLeaf = nullptr;
            currentCursor = Cursor::Default;
        }
        if (containsNode(subtree, pressedLeaf)) {
            pressedLeaf = nullptr;
            mousePressed = false;
            pressedButton = MouseButton::None;
        }
        if (containsNode(subtree, selectingInput)) {
            selectingInput = nullptr;
            selectingInputAnchorOffset = 0;
        }
        if (containsNode(subtree, selectingInputAtomicAnchor)) {
            selectingInputAtomicAnchor = nullptr;
            selectingInputDragged = false;
        }
        if (containsNode(subtree, selectingAtomicHost)) {
            selectingAtomicHost = nullptr;
            selectingInputDragged = false;
        }
        if (containsNode(subtree, selectingText)) {
            selectingText = nullptr;
        }
        if (containsNode(subtree, selectedText)) {
            selectedText = nullptr;
        }
        if (containsNode(subtree, scrollingNode)) {
            scrollingNode = nullptr;
            scrollingAxis = ScrollbarAxis::None;
            scrollbarDragOffset = 0.0f;
        }
        for (auto it = editableLineCache.begin(); it != editableLineCache.end();) {
            if (containsNode(subtree, it->first)) {
                it = editableLineCache.erase(it);
            } else {
                ++it;
            }
        }
    }

    void clearInteractionForDisabledSubtree(const Node& subtree) {
        if (containsNode(subtree, contentEditableSelectionAnchor) ||
            containsNode(subtree, contentEditableSelectionFocus) ||
            containsNode(subtree, contentEditableAtomicSelectionHost)) {
            clearCrossContentEditableSelection();
        }
        if (containsNode(subtree, focusedNode)) {
            setFocusedNode(nullptr);
        }
        if (containsNode(subtree, openSelect)) {
            closeOpenSelect();
        }
        if (containsNode(subtree, hoveredLeaf)) {
            hoveredLeaf = nullptr;
            currentCursor = Cursor::Default;
        }
        if (containsNode(subtree, pressedLeaf)) {
            pressedLeaf = nullptr;
            mousePressed = false;
            pressedButton = MouseButton::None;
        }
        if (containsNode(subtree, selectingInput)) {
            selectingInput = nullptr;
            selectingInputAnchorOffset = 0;
        }
        if (containsNode(subtree, selectingInputAtomicAnchor)) {
            selectingInputAtomicAnchor = nullptr;
            selectingInputDragged = false;
        }
        if (containsNode(subtree, selectingAtomicHost)) {
            selectingAtomicHost = nullptr;
            selectingInputDragged = false;
        }
        if (containsNode(subtree, selectingText)) {
            selectingText = nullptr;
        }
        if (containsNode(subtree, selectedText)) {
            selectedText = nullptr;
        }
        if (containsNode(subtree, scrollingNode)) {
            scrollingNode = nullptr;
            scrollingAxis = ScrollbarAxis::None;
            scrollbarDragOffset = 0.0f;
        }
        if (document.root) {
            std::vector<Node*> hovered;
            std::vector<Node*> active;
            collectChain(hoveredLeaf, hovered);
            collectChain(pressedLeaf, active);
            updateStateTree(*document.root, hovered, active);
        }
    }

    void finishDocumentMutation() {
        renderer.clearNodeCaches();
        editableLineCache.clear();
        if (document.root) {
            initializeCheckableStates(*document.root);
            synchronizeSelectStatesAfterMutation(*document.root);
        }
        if (document.type == DocumentType::Page) {
            mediaController.sync(document);
        }
        if (document.root) {
            std::vector<Node*> hovered;
            std::vector<Node*> active;
            collectChain(hoveredLeaf, hovered);
            collectChain(pressedLeaf, active);
            updateStateTree(*document.root, hovered, active);
        }
        requestLayout();
    }

    bool installDocument(Document next, DocumentType expectedType) {
        if (next.type != expectedType) {
            const std::string expected =
                expectedType == DocumentType::Layout ? "layout" : "page";
            const std::string actual =
                next.type == DocumentType::Layout ? "layout" : "page";
            lastError = "expected " + expected + " document, found " + actual;
            return false;
        }

        mediaController.close();
        document = std::move(next);
        renderer.clearCaches();
        editableLineCache.clear();
        activeAnimations.clear();
        keyframeAnimations.clear();
        keyframeFramePending = false;
        pendingBottomScrollIds.clear();
        if (document.root) {
            rebindParents(*document.root, nullptr);
            prepareContentEditableTree(*document.root);
            initializeCheckableStates(*document.root);
            initializeSelectStates(*document.root);
        }
        hasDocument = true;
        dirty = true;
        mousePressed = false;
        pressedButton = MouseButton::None;
        hoveredLeaf = nullptr;
        pressedLeaf = nullptr;
        focusedNode = nullptr;
        openSelect = nullptr;
        selectingInput = nullptr;
        selectingInputAnchorOffset = 0;
        selectingInputAtomicAnchor = nullptr;
        selectingAtomicHost = nullptr;
        selectingInputDragged = false;
        selectingText = nullptr;
        selectedText = nullptr;
        contentEditableSelectionAnchor = nullptr;
        contentEditableSelectionAnchorOffset = 0;
        contentEditableSelectionFocus = nullptr;
        contentEditableSelectionFocusOffset = 0;
        contentEditableAtomicSelectionHost = nullptr;
        scrollingNode = nullptr;
        scrollingAxis = ScrollbarAxis::None;
        scrollbarDragOffset = 0.0f;
        currentCursor = Cursor::Default;
        lastError.clear();
        recomputeAndLayout();
        return true;
    }

    RuntimeOptions options;
    DocumentParser parser;
    LayoutEngine layoutEngine;
    SkiaRenderer renderer;
    MediaController mediaController;
    Document document;
    int width = 1;
    int height = 1;
    float dpiScale = 1.0f;
    bool hasDocument = false;
    bool dirty = true;
    int updateDepth = 0;
    bool layoutPending = false;
    bool mousePressed = false;
    MouseButton pressedButton = MouseButton::None;
    Node* hoveredLeaf = nullptr;
    Node* pressedLeaf = nullptr;
    Node* focusedNode = nullptr;
    Node* openSelect = nullptr;
    Node* selectingInput = nullptr;
    size_t selectingInputAnchorOffset = 0;
    Node* selectingInputAtomicAnchor = nullptr;
    Node* selectingAtomicHost = nullptr;
    bool selectingInputDragged = false;
    Node* selectingText = nullptr;
    Node* selectedText = nullptr;
    Node* contentEditableSelectionAnchor = nullptr;
    size_t contentEditableSelectionAnchorOffset = 0;
    Node* contentEditableSelectionFocus = nullptr;
    size_t contentEditableSelectionFocusOffset = 0;
    Node* contentEditableAtomicSelectionHost = nullptr;
    Node* scrollingNode = nullptr;
    ScrollbarAxis scrollingAxis = ScrollbarAxis::None;
    float scrollbarDragOffset = 0.0f;
    Cursor currentCursor = Cursor::Default;
    std::unordered_map<const Node*, EditableLineCacheEntry> editableLineCache;
    std::vector<ActiveAnimation> activeAnimations;
    std::vector<ActiveKeyframeAnimation> keyframeAnimations;
    double animationTimeSeconds = 0.0;
    bool keyframeFramePending = false;
    std::vector<std::string> pendingBottomScrollIds;
    std::string lastError;
    size_t contentEditableNodeSerial = 0;
};

Runtime::Runtime(RuntimeOptions options) : impl_(std::make_unique<Impl>(std::move(options))) {}

Runtime::~Runtime() {
    if (impl_) {
        impl_->mediaController.close();
        impl_->renderer.shutdownCaches();
    }
}

bool Runtime::loadDocument(const std::string& path) {
    return loadDocument(path, DocumentType::Page);
}

bool Runtime::loadDocument(const std::string& path,
                           DocumentType expectedType) {
    Document next;
    std::string error;
    if (!impl_->parser.loadFile(path, next, error)) {
        impl_->lastError = std::move(error);
        return false;
    }
    return impl_->installDocument(std::move(next), expectedType);
}

bool Runtime::loadDocumentFromString(std::string_view html, std::string_view basePath) {
    return loadDocumentFromString(html, DocumentType::Page, basePath);
}

bool Runtime::loadDocumentFromString(std::string_view html,
                                     DocumentType expectedType,
                                     std::string_view basePath) {
    Document next;
    std::string error;
    if (!impl_->parser.loadString(html, basePath, next, error)) {
        impl_->lastError = std::move(error);
        return false;
    }
    return impl_->installDocument(std::move(next), expectedType);
}

void Runtime::resize(int width, int height, float dpiScale) {
    width = std::max(1, width);
    height = std::max(1, height);
    dpiScale = std::max(0.1f, dpiScale);
    if (width == impl_->width && height == impl_->height && dpiScale == impl_->dpiScale) {
        impl_->flushLayout();
        return;
    }

    impl_->width = width;
    impl_->height = height;
    impl_->dpiScale = dpiScale;
    impl_->requestLayout();
}

void Runtime::beginUpdate() {
    ++impl_->updateDepth;
}

void Runtime::endUpdate() {
    if (impl_->updateDepth <= 0) {
        return;
    }
    --impl_->updateDepth;
    if (impl_->updateDepth == 0) {
        impl_->flushLayout();
    }
}

bool Runtime::handleEvent(const Event& event) {
    if (!impl_->hasDocument || !impl_->document.root ||
        impl_->document.type == DocumentType::Layout) {
        return false;
    }

    RuntimeUpdateBatch eventUpdate(*this);
    const float scale = impl_->effectiveScale();
    const float x = event.x / scale;
    const float y = event.y / scale;
    const float viewportWidth = static_cast<float>(impl_->width) / scale;
    const float viewportHeight = static_cast<float>(impl_->height) / scale;
    const bool pointerEvent = isPointerEvent(event.type);
    Node* popupHit = nullptr;
    bool pointInSelectPopup = false;
    if (pointerEvent && event.type != EventType::MouseLeave &&
        impl_->openSelect) {
        const SelectPopupGeometry geometry = selectPopupGeometry(
            *impl_->openSelect,
            viewportWidth,
            viewportHeight);
        pointInSelectPopup = geometry.rect.contains(x, y);
        if (const std::optional<size_t> optionIndex =
                selectPopupOptionAtPoint(*impl_->openSelect,
                                         x,
                                         y,
                                         viewportWidth,
                                         viewportHeight)) {
            std::vector<Node*> options = selectOptions(*impl_->openSelect);
            if (*optionIndex < options.size()) {
                popupHit = options[*optionIndex];
            }
        }
    }
    Node* hit = pointerEvent && event.type != EventType::MouseLeave
        ? (popupHit
               ? popupHit
               : (pointInSelectPopup
                      ? impl_->openSelect
                      : hitTest(*impl_->document.root, x, y)))
        : nullptr;
    std::optional<ScrollbarHit> scrollbarHit = pointerEvent &&
            event.type != EventType::MouseLeave && !pointInSelectPopup
        ? scrollbarHitTest(*impl_->document.root, x, y)
        : std::nullopt;
    const auto cursorAtPoint = [&](Node* leaf) {
        if (const std::optional<Cursor> cursor = explicitCursorForNode(leaf)) {
            return *cursor;
        }
        if (Node* selectable = selectableTextTarget(leaf)) {
            const size_t index = impl_->selectableIndexAtPoint(*selectable, x, y);
            if (selectableLinkAtIndex(*selectable, index)) {
                return Cursor::Pointer;
            }
        }
        return defaultCursorForNode(leaf);
    };
    if (pointerEvent) {
        if (event.type == EventType::MouseLeave) {
            impl_->currentCursor = Cursor::Default;
        } else if (impl_->mousePressed && impl_->pressedLeaf) {
            impl_->currentCursor = cursorForNode(impl_->pressedLeaf);
        } else if (scrollbarHit) {
            impl_->currentCursor = scrollbarHit->axis == ScrollbarAxis::Horizontal ? Cursor::EWResize : Cursor::NSResize;
        } else {
            impl_->currentCursor = cursorAtPoint(hit);
        }
    }
    bool consumed = false;
    bool stateChanged = false;
    bool textChanged = false;
    bool layoutNeeded = false;
    bool scrollChanged = false;
    Node* scrolledNode = nullptr;

    switch (event.type) {
    case EventType::MouseMove: {
        if (impl_->scrollingNode && impl_->mousePressed) {
            const float pointer = impl_->scrollingAxis == ScrollbarAxis::Vertical ? y : x;
            scrollChanged = updateScrollFromScrollbar(*impl_->scrollingNode,
                                                      impl_->scrollingAxis,
                                                      pointer,
                                                      impl_->scrollbarDragOffset) || scrollChanged;
            scrolledNode = scrollChanged ? impl_->scrollingNode : scrolledNode;
            consumed = true;
        } else if (impl_->selectingInput && impl_->mousePressed) {
            Node* focus = impl_->editingTargetAtPoint(hit, x, y);
            if (focus &&
                contentEditableEditingHost(focus) ==
                    contentEditableEditingHost(impl_->selectingInput)) {
                const size_t index =
                    impl_->editableIndexAtPoint(*focus, x, y);
                stateChanged = impl_->setEditingSelection(
                    *impl_->selectingInput,
                    impl_->selectingInputAnchorOffset,
                    *focus,
                    index) || stateChanged;
                if (Node* host = contentEditableEditingHost(focus)) {
                    stateChanged =
                        impl_->updateContentEditableAtomicSelection(
                            *host,
                            *impl_->selectingInput,
                            *focus,
                            impl_->selectingInputAtomicAnchor,
                            contentEditableAtomicTarget(hit)) ||
                        stateChanged;
                }
                impl_->selectingInputDragged = true;
                consumed = true;
            }
        } else if (impl_->selectingAtomicHost && impl_->mousePressed) {
            Node* focusAtomic = contentEditableAtomicTarget(hit);
            if (focusAtomic &&
                contentEditableHostAround(hit) ==
                    impl_->selectingAtomicHost) {
                stateChanged =
                    impl_->updateContentEditableAtomicUnitSelection(
                        *impl_->selectingAtomicHost,
                        impl_->selectingInputAtomicAnchor,
                        focusAtomic) ||
                    stateChanged;
                impl_->selectingInputDragged = true;
                consumed = true;
            }
        } else if (impl_->selectingText && impl_->mousePressed) {
            const size_t index = impl_->selectableIndexAtPoint(*impl_->selectingText, x, y);
            stateChanged = setSelectableSelection(*impl_->selectingText,
                                                  impl_->selectingText->selectionAnchor,
                                                  index) || stateChanged;
            consumed = true;
        }
        if (impl_->openSelect && popupHit) {
            const std::optional<size_t> optionIndex =
                selectOptionIndex(*impl_->openSelect, popupHit);
            if (optionIndex &&
                impl_->openSelect->highlightedOptionIndex != optionIndex) {
                impl_->openSelect->highlightedOptionIndex = optionIndex;
                stateChanged = true;
            }
            consumed = true;
        } else if (pointInSelectPopup) {
            consumed = true;
        } else if (Node* select = owningSelect(hit);
                   select && isSelectListBox(*select)) {
            const std::optional<size_t> optionIndex =
                selectListOptionAtPoint(*select, x, y);
            if (optionIndex &&
                select->highlightedOptionIndex != optionIndex) {
                select->highlightedOptionIndex = optionIndex;
                stateChanged = true;
            }
            consumed = true;
        }
        if (hit != impl_->hoveredLeaf) {
            impl_->hoveredLeaf = hit;
            stateChanged = true;
        }
        Node* actionSource = impl_->mousePressed && impl_->pressedLeaf ? impl_->pressedLeaf : hit;
        if (Node* target = actionTarget(actionSource); target && impl_->options.onElementEvent) {
            impl_->options.onElementEvent(makeElementEvent(ElementEventType::MouseMove, *target, event, x, y));
        }
        break;
    }
    case EventType::MouseLeave:
        if (hit != impl_->hoveredLeaf) {
            impl_->hoveredLeaf = hit;
            stateChanged = true;
        }
        consumed = impl_->mousePressed && isPointerConsumingTarget(impl_->pressedLeaf);
        break;
    case EventType::MouseDown:
        if (event.button == MouseButton::None) {
            return false;
        }
        impl_->mousePressed = true;
        impl_->pressedButton = event.button;
        impl_->pressedLeaf = hit;
        impl_->hoveredLeaf = hit;
        if (impl_->openSelect && owningSelect(hit) != impl_->openSelect) {
            stateChanged = impl_->closeOpenSelect() || stateChanged;
            layoutNeeded = true;
        }
        if (scrollbarHit) {
            impl_->scrollingNode = scrollbarHit->node;
            impl_->scrollingAxis = scrollbarHit->axis;
            impl_->scrollbarDragOffset = scrollbarHit->dragOffset;
            impl_->selectingInput = nullptr;
            impl_->selectingInputAtomicAnchor = nullptr;
            impl_->selectingAtomicHost = nullptr;
            impl_->selectingInputDragged = false;
            impl_->selectingText = nullptr;
            const float pointer = impl_->scrollingAxis == ScrollbarAxis::Vertical ? y : x;
            scrollChanged = updateScrollFromScrollbar(*impl_->scrollingNode,
                                                      impl_->scrollingAxis,
                                                      pointer,
                                                      impl_->scrollbarDragOffset) || scrollChanged;
            scrolledNode = scrollChanged ? impl_->scrollingNode : scrolledNode;
            consumed = true;
        } else if (Node* checkable = associatedCheckableTarget(
                       hit,
                       *impl_->document.root)) {
            stateChanged = impl_->setFocusedNode(checkable) || stateChanged;
            impl_->selectingInput = nullptr;
            impl_->selectingInputAtomicAnchor = nullptr;
            impl_->selectingAtomicHost = nullptr;
            impl_->selectingInputDragged = false;
            impl_->selectingText = nullptr;
            if (impl_->selectedText) {
                stateChanged = clearSelectableSelection(*impl_->selectedText) ||
                               stateChanged;
                impl_->selectedText = nullptr;
            }
            consumed = true;
            stateChanged = true;
            layoutNeeded = true;
        } else if (Node* select = owningSelect(hit);
                   select && !select->attributes.contains("disabled")) {
            stateChanged = impl_->setFocusedNode(select) || stateChanged;
            impl_->selectingInput = nullptr;
            impl_->selectingInputAtomicAnchor = nullptr;
            impl_->selectingAtomicHost = nullptr;
            impl_->selectingInputDragged = false;
            impl_->selectingText = nullptr;
            if (impl_->selectedText) {
                stateChanged = clearSelectableSelection(*impl_->selectedText) ||
                               stateChanged;
                impl_->selectedText = nullptr;
            }
            consumed = true;
            stateChanged = true;
            layoutNeeded = true;
        } else if (Node* input = impl_->editingTargetAtPoint(hit, x, y)) {
            const bool wasFocused = impl_->focusedNode == input;
            const size_t index = impl_->editableIndexAtPoint(*input, x, y);
            Node* anchorNode = input;
            size_t anchorOffset = index;
            if (event.shiftKey && impl_->hasCrossContentEditableSelection()) {
                anchorNode = impl_->contentEditableSelectionAnchor;
                anchorOffset = impl_->contentEditableSelectionAnchorOffset;
            } else if (event.shiftKey && wasFocused) {
                anchorOffset = hasInputSelection(*input)
                    ? input->selectionAnchor
                    : input->cursorIndex;
            } else if (event.shiftKey && impl_->focusedNode &&
                       contentEditableEditingHost(impl_->focusedNode) ==
                           contentEditableEditingHost(input)) {
                anchorNode = impl_->focusedNode;
                anchorOffset = hasInputSelection(*anchorNode)
                    ? anchorNode->selectionAnchor
                    : anchorNode->cursorIndex;
            } else {
                anchorNode = input;
                anchorOffset = index;
            }
            stateChanged = impl_->setEditingSelection(
                *anchorNode,
                anchorOffset,
                *input,
                index) || stateChanged;
            layoutNeeded = true;
            impl_->selectingInput = anchorNode;
            impl_->selectingInputAnchorOffset = anchorOffset;
            impl_->selectingInputAtomicAnchor =
                contentEditableAtomicTarget(hit);
            impl_->selectingAtomicHost = nullptr;
            impl_->selectingInputDragged = false;
            impl_->selectingText = nullptr;
            if (impl_->selectedText) {
                stateChanged = clearSelectableSelection(*impl_->selectedText) || stateChanged;
                layoutNeeded = true;
                impl_->selectedText = nullptr;
            }
            stateChanged = true;
            layoutNeeded = true;
            consumed = true;
        } else if (Node* atomic = contentEditableAtomicTarget(hit);
                   atomic && !actionTarget(hit)) {
            stateChanged = impl_->setFocusedNode(nullptr) || stateChanged;
            layoutNeeded = true;
            if (impl_->selectedText) {
                stateChanged =
                    clearSelectableSelection(*impl_->selectedText) ||
                    stateChanged;
                impl_->selectedText = nullptr;
            }
            impl_->selectingInput = nullptr;
            impl_->selectingInputAtomicAnchor = atomic;
            impl_->selectingAtomicHost = contentEditableHostAround(hit);
            impl_->selectingInputDragged = false;
            impl_->selectingText = nullptr;
        } else if (Node* selectable = selectableTextTarget(hit)) {
            stateChanged = impl_->setFocusedNode(nullptr) || stateChanged;
            layoutNeeded = true;
            if (impl_->selectedText && impl_->selectedText != selectable) {
                stateChanged = clearSelectableSelection(*impl_->selectedText) || stateChanged;
                layoutNeeded = true;
            }
            const size_t selectionAnchor = (event.shiftKey && hasSelectableSelection(*selectable))
                ? selectable->selectionAnchor
                : impl_->selectableIndexAtPoint(*selectable, x, y);
            const size_t index = impl_->selectableIndexAtPoint(*selectable, x, y);
            if (event.shiftKey) {
                setSelectableSelection(*selectable, selectionAnchor, index);
            } else {
                setSelectableCursor(*selectable, index);
            }
            impl_->selectingInput = nullptr;
            impl_->selectingInputAtomicAnchor = nullptr;
            impl_->selectingAtomicHost = nullptr;
            impl_->selectingInputDragged = false;
            impl_->selectingText = selectable;
            impl_->selectedText = selectable;
            stateChanged = true;
            layoutNeeded = true;
        } else {
            impl_->selectingInput = nullptr;
            impl_->selectingInputAtomicAnchor = nullptr;
            impl_->selectingAtomicHost = nullptr;
            impl_->selectingInputDragged = false;
            impl_->selectingText = nullptr;
            if (impl_->selectedText) {
                stateChanged = clearSelectableSelection(*impl_->selectedText) || stateChanged;
                layoutNeeded = true;
                impl_->selectedText = nullptr;
            }
            stateChanged = impl_->setFocusedNode(nullptr) || stateChanged;
            layoutNeeded = layoutNeeded || stateChanged;
        }
        consumed = consumed || isPointerConsumingTarget(hit);
        if (Node* target = mouseEventTarget(hit); target && impl_->options.onElementEvent) {
            impl_->options.onElementEvent(makeElementEvent(ElementEventType::MouseDown, *target, event, x, y));
        }
        stateChanged = true;
        layoutNeeded = true;
        break;
    case EventType::MouseDoubleClick:
        if (event.button == MouseButton::None) {
            return false;
        }
        impl_->mousePressed = true;
        impl_->pressedButton = event.button;
        impl_->pressedLeaf = hit;
        impl_->hoveredLeaf = hit;
        if (Node* input = impl_->editingTargetAtPoint(hit, x, y)) {
            stateChanged = impl_->setFocusedNode(input) || stateChanged;
            layoutNeeded = true;
            const size_t index = impl_->editableIndexAtPoint(*input, x, y);
            selectInputWordAt(*input, index);
            impl_->selectingInput = nullptr;
            impl_->selectingInputAtomicAnchor = nullptr;
            impl_->selectingAtomicHost = nullptr;
            impl_->selectingInputDragged = false;
            impl_->selectingText = nullptr;
            consumed = true;
            stateChanged = true;
            layoutNeeded = true;
        } else if (Node* selectable = selectableTextTarget(hit)) {
            stateChanged = impl_->setFocusedNode(nullptr) || stateChanged;
            layoutNeeded = true;
            if (impl_->selectedText && impl_->selectedText != selectable) {
                stateChanged = clearSelectableSelection(*impl_->selectedText) || stateChanged;
                layoutNeeded = true;
            }
            const SkiaRenderer::TextHitResult textHit =
                impl_->selectableHitAtPoint(*selectable, x, y);
            if (textHit.insideText) {
                selectSelectableWordAt(*selectable, textHit.index);
            } else {
                selectAllSelectable(*selectable);
            }
            impl_->selectingInput = nullptr;
            impl_->selectingInputAtomicAnchor = nullptr;
            impl_->selectingAtomicHost = nullptr;
            impl_->selectingInputDragged = false;
            impl_->selectingText = nullptr;
            impl_->selectedText = selectable;
            consumed = true;
            stateChanged = true;
            layoutNeeded = true;
        } else {
            consumed = isPointerConsumingTarget(hit);
        }
        consumed = consumed || isPointerConsumingTarget(hit);
        if (Node* target = mouseEventTarget(hit); target && impl_->options.onElementEvent) {
            impl_->options.onElementEvent(makeElementEvent(ElementEventType::MouseDown, *target, event, x, y));
        }
        stateChanged = true;
        layoutNeeded = true;
        break;
    case EventType::MouseUp: {
        if (event.button == MouseButton::None) {
            return false;
        }
        Node* pressed = impl_->pressedLeaf;
        Node* pressedAction = actionTarget(pressed);
        Node* releasedAction = actionTarget(hit);
        const bool click = pressedAction &&
                           pressedAction == releasedAction &&
                           event.button == impl_->pressedButton &&
                           !impl_->selectingInputDragged;
        const bool pressedConsumesPointer = isPointerConsumingTarget(pressed);
        const bool hitConsumesPointer = isPointerConsumingTarget(hit);
        if (impl_->selectingInput) {
            Node* focus = impl_->editingTargetAtPoint(hit, x, y);
            if (focus &&
                contentEditableEditingHost(focus) ==
                    contentEditableEditingHost(impl_->selectingInput)) {
                const size_t index =
                    impl_->editableIndexAtPoint(*focus, x, y);
                stateChanged = impl_->setEditingSelection(
                    *impl_->selectingInput,
                    impl_->selectingInputAnchorOffset,
                    *focus,
                    index) || stateChanged;
                if (impl_->selectingInputDragged) {
                    if (Node* host = contentEditableEditingHost(focus)) {
                        stateChanged =
                            impl_->updateContentEditableAtomicSelection(
                                *host,
                                *impl_->selectingInput,
                                *focus,
                                impl_->selectingInputAtomicAnchor,
                                contentEditableAtomicTarget(hit)) ||
                            stateChanged;
                    }
                }
            }
            impl_->selectingInput = nullptr;
            impl_->selectingInputAnchorOffset = 0;
            impl_->selectingInputAtomicAnchor = nullptr;
            impl_->selectingInputDragged = false;
        }
        if (impl_->selectingText) {
            const size_t index = impl_->selectableIndexAtPoint(*impl_->selectingText, x, y);
            stateChanged = setSelectableSelection(*impl_->selectingText,
                                                  impl_->selectingText->selectionAnchor,
                                                  index) || stateChanged;
            impl_->selectingText = nullptr;
        }
        std::optional<ElementEvent> mouseUpEvent;
        std::optional<ElementEvent> clickEvent;
        std::optional<ElementEvent> selectableLinkEvent;
        std::optional<ElementEvent> selectInputEvent;
        std::optional<ElementEvent> selectChangeEvent;
        Node* pressedOption = optionTarget(pressed);
        Node* releasedOption = optionTarget(hit);
        Node* pressedSelect = owningSelect(pressed);
        Node* releasedSelect = owningSelect(hit);
        Node* pressedCheckable = associatedCheckableTarget(
            pressed,
            *impl_->document.root);
        Node* releasedCheckable = associatedCheckableTarget(
            hit,
            *impl_->document.root);
        if (event.button == MouseButton::Left && pressedCheckable &&
            pressedCheckable == releasedCheckable) {
            const bool valueChanged = isCheckboxNode(*pressedCheckable)
                ? setCheckableState(*pressedCheckable,
                                    !pressedCheckable->checked)
                : setCheckableState(*pressedCheckable, true);
            stateChanged = valueChanged || stateChanged;
            consumed = true;
            hit = pressedCheckable;
            if (impl_->options.onElementEvent) {
                mouseUpEvent = makeElementEvent(
                    ElementEventType::MouseUp,
                    *pressedCheckable,
                    event,
                    x,
                    y);
                clickEvent = makeElementEvent(
                    ElementEventType::Click,
                    *pressedCheckable,
                    event,
                    x,
                    y);
                if (valueChanged) {
                    selectInputEvent = makeElementEvent(
                        ElementEventType::Input,
                        *pressedCheckable,
                        event,
                        x,
                        y);
                    selectChangeEvent = makeElementEvent(
                        ElementEventType::Change,
                        *pressedCheckable,
                        event,
                        x,
                        y);
                }
            }
        } else if (event.button == MouseButton::Left && pressedSelect &&
            pressedSelect == releasedSelect &&
            !pressedSelect->attributes.contains("disabled")) {
            if (isSelectListBox(*pressedSelect)) {
                const std::optional<size_t> optionIndex =
                    selectListOptionAtPoint(*pressedSelect, x, y);
                const bool valueChanged = optionIndex &&
                    (isMultipleSelect(*pressedSelect)
                         ? toggleSelectOptionAt(*pressedSelect,
                                                *optionIndex,
                                                event.ctrlKey,
                                                event.shiftKey)
                         : selectOptionAt(*pressedSelect, *optionIndex));
                stateChanged = valueChanged || stateChanged;
                if (valueChanged && impl_->options.onElementEvent) {
                    selectInputEvent = makeElementEvent(
                        ElementEventType::Input,
                        *pressedSelect,
                        event,
                        x,
                        y);
                    selectChangeEvent = makeElementEvent(
                        ElementEventType::Change,
                        *pressedSelect,
                        event,
                        x,
                        y);
                }
                hit = pressedSelect;
                consumed = true;
                layoutNeeded = true;
            } else if (pressedOption && pressedOption == releasedOption &&
                !isOptionDisabled(*pressedOption)) {
                const std::optional<size_t> optionIndex =
                    selectOptionIndex(*pressedSelect, pressedOption);
                const bool valueChanged = optionIndex &&
                    selectOptionAt(*pressedSelect, *optionIndex);
                stateChanged = impl_->closeOpenSelect() || stateChanged;
                if (valueChanged && impl_->options.onElementEvent) {
                    selectInputEvent = makeElementEvent(
                        ElementEventType::Input,
                        *pressedSelect,
                        event,
                        x,
                        y);
                    selectChangeEvent = makeElementEvent(
                        ElementEventType::Change,
                        *pressedSelect,
                        event,
                        x,
                        y);
                }
                hit = pressedSelect;
                consumed = true;
                layoutNeeded = true;
            } else if (!pressedOption && !releasedOption) {
                if (pressedSelect->selectOpen) {
                    stateChanged = impl_->closeOpenSelect() || stateChanged;
                } else {
                    stateChanged =
                        impl_->openSelectControl(*pressedSelect) ||
                        stateChanged;
                }
                consumed = true;
                layoutNeeded = true;
            }
        }
        if (Node* target = pressedAction ? pressedAction : releasedAction;
            target && impl_->options.onElementEvent) {
            mouseUpEvent = makeElementEvent(
                ElementEventType::MouseUp, *target, event, x, y);
        } else if (event.button == MouseButton::Right && impl_->options.onElementEvent) {
            Node* selectable = selectableTextTarget(pressed);
            if (selectable && selectable == selectableTextTarget(hit)) {
                mouseUpEvent = makeElementEvent(
                    ElementEventType::MouseUp, *selectable, event, x, y);
            }
        }
        Node* pressedSelectable = selectableTextTarget(pressed);
        const bool selectableLinkCandidate =
            event.button == MouseButton::Left &&
            pressedSelectable &&
            pressedSelectable == selectableTextTarget(hit) &&
            impl_->options.onElementEvent;
        if (selectableLinkCandidate) {
            const bool selectedText =
                pressedSelectable->selectionStart != pressedSelectable->selectionEnd;
            const size_t index =
                impl_->selectableIndexAtPoint(*pressedSelectable, x, y);
            if (!selectedText) {
                if (const Node::TextLink* link = selectableLinkAtIndex(
                        *pressedSelectable, index)) {
                    selectableLinkEvent = makeSelectableLinkEvent(
                        *pressedSelectable, *link, event, x, y);
                }
            }
        }
        if (click && !selectableLinkEvent) {
            if (impl_->options.onElementEvent) {
                clickEvent = makeElementEvent(
                    ElementEventType::Click, *pressedAction, event, x, y);
            }
        } else if (event.button == MouseButton::Left &&
                   !selectableLinkCandidate) {
            consumed = pressedConsumesPointer || hitConsumesPointer;
        }
        if (mouseUpEvent) {
            impl_->options.onElementEvent(*mouseUpEvent);
        }
        if (clickEvent) {
            impl_->options.onElementEvent(*clickEvent);
        } else if (selectableLinkEvent) {
            impl_->options.onElementEvent(*selectableLinkEvent);
        }
        if (selectInputEvent) {
            impl_->options.onElementEvent(*selectInputEvent);
        }
        if (selectChangeEvent) {
            impl_->options.onElementEvent(*selectChangeEvent);
        }
        consumed = consumed || hitConsumesPointer || pressedConsumesPointer;
        if (!containsNode(*impl_->document.root, hit)) {
            hit = nullptr;
        }
        if (scrollbarHit &&
            !containsNode(*impl_->document.root, scrollbarHit->node)) {
            scrollbarHit.reset();
        }
        impl_->mousePressed = false;
        impl_->pressedButton = MouseButton::None;
        impl_->pressedLeaf = nullptr;
        impl_->selectingText = nullptr;
        impl_->selectingInputAtomicAnchor = nullptr;
        impl_->selectingAtomicHost = nullptr;
        impl_->selectingInputDragged = false;
        impl_->scrollingNode = nullptr;
        impl_->scrollingAxis = ScrollbarAxis::None;
        impl_->scrollbarDragOffset = 0.0f;
        impl_->hoveredLeaf = hit;
        impl_->currentCursor = scrollbarHit
            ? (scrollbarHit->axis == ScrollbarAxis::Horizontal ? Cursor::EWResize : Cursor::NSResize)
            : cursorAtPoint(hit);
        stateChanged = true;
        layoutNeeded = true;
        break;
    }
    case EventType::MouseWheel: {
        if (impl_->openSelect &&
            (pointInSelectPopup || owningSelect(hit) == impl_->openSelect)) {
            const std::vector<Node*> options = selectOptions(*impl_->openSelect);
            const SelectPopupGeometry geometry = selectPopupGeometry(
                *impl_->openSelect,
                viewportWidth,
                viewportHeight);
            if (options.size() > geometry.visibleOptionCount) {
                const size_t maxFirst =
                    options.size() - geometry.visibleOptionCount;
                const int direction = event.wheelDelta > 0.0f ? -1 : 1;
                const size_t previous = geometry.firstOption;
                impl_->openSelect->highlightedOptionIndex.reset();
                if (direction < 0) {
                    impl_->openSelect->selectPopupFirstOption =
                        previous == 0 ? 0 : previous - 1;
                } else {
                    impl_->openSelect->selectPopupFirstOption =
                        std::min(maxFirst, previous + 1);
                }
                stateChanged =
                    previous != impl_->openSelect->selectPopupFirstOption ||
                    stateChanged;
            }
            consumed = true;
            break;
        }
        if (Node* select = owningSelect(hit);
            select && isSelectListBox(*select)) {
            const size_t optionCount = selectOptions(*select).size();
            const size_t visible = selectListVisibleRowCount(*select);
            if (optionCount > visible) {
                const size_t previous = select->selectPopupFirstOption;
                const size_t maxFirst = optionCount - visible;
                if (event.wheelDelta > 0.0f) {
                    select->selectPopupFirstOption = previous == 0
                        ? 0
                        : previous - 1;
                } else if (event.wheelDelta < 0.0f) {
                    select->selectPopupFirstOption =
                        std::min(maxFirst, previous + 1);
                }
                stateChanged = previous != select->selectPopupFirstOption ||
                               stateChanged;
            }
            consumed = true;
            break;
        }
        const float step = event.wheelDelta == 0.0f ? 0.0f : -event.wheelDelta / 120.0f * 48.0f;
        const float dx = event.shiftKey ? step : 0.0f;
        const float dy = event.shiftKey ? 0.0f : step;
        scrollChanged = impl_->scrollNearest(hit, dx, dy, &scrolledNode);
        consumed = scrollChanged || scrollbarHit.has_value() || isPointerConsumingTarget(hit);
        if (Node* target = mouseEventTarget(hit);
            target && impl_->options.onElementEvent) {
            impl_->options.onElementEvent(makeElementEvent(
                ElementEventType::MouseWheel, *target, event, x, y));
        }
        break;
    }
    case EventType::KeyDown: {
        if (event.isComposing) {
            return false;
        }
        Node* input = impl_->focusedNode;
        constexpr unsigned kBackspace = 0x08;
        constexpr unsigned kEnter = 0x0D;
        constexpr unsigned kEscape = 0x1B;
        constexpr unsigned kSpace = 0x20;
        constexpr unsigned kEnd = 0x23;
        constexpr unsigned kHome = 0x24;
        constexpr unsigned kLeft = 0x25;
        constexpr unsigned kUp = 0x26;
        constexpr unsigned kRight = 0x27;
        constexpr unsigned kDown = 0x28;
        constexpr unsigned kDelete = 0x2E;

        if (event.ctrlKey && event.key == 'C' &&
            impl_->contentEditableAtomicSelectionHost) {
            const ClipboardContent content =
                impl_->selectedContentEditableClipboardContent();
            if (!content.items.empty()) {
                impl_->writeClipboardContent(content);
                consumed = true;
            }
            break;
        }
        if (input && isCheckableNode(*input)) {
            if (impl_->options.onElementKeyDown) {
                const ElementEvent keyEvent = makeElementEvent(
                    ElementEventType::KeyDown,
                    *input,
                    event,
                    x,
                    y);
                if (impl_->options.onElementKeyDown(keyEvent)) {
                    consumed = true;
                    break;
                }
            }
            Node* activated = input;
            bool dispatchClick = false;
            bool valueChanged = false;
            if (event.key == kSpace) {
                dispatchClick = true;
                valueChanged = isCheckboxNode(*activated)
                    ? setCheckableState(*activated, !activated->checked)
                    : setCheckableState(*activated, true);
                consumed = true;
            } else if (isRadioNode(*input) &&
                       (event.key == kLeft || event.key == kUp ||
                        event.key == kRight || event.key == kDown)) {
                const int direction = event.key == kLeft || event.key == kUp
                    ? -1
                    : 1;
                if (Node* adjacent = adjacentRadioInGroup(*input, direction)) {
                    activated = adjacent;
                    stateChanged = impl_->setFocusedNode(activated) ||
                                   stateChanged;
                    valueChanged = setCheckableState(*activated, true);
                }
                consumed = true;
            }
            if (consumed) {
                stateChanged = valueChanged || stateChanged;
                if (impl_->options.onElementEvent) {
                    std::optional<ElementEvent> clickEvent;
                    std::optional<ElementEvent> inputEvent;
                    std::optional<ElementEvent> changeEvent;
                    if (dispatchClick) {
                        clickEvent = makeElementEvent(
                            ElementEventType::Click,
                            *activated,
                            event,
                            x,
                            y);
                    }
                    if (valueChanged) {
                        inputEvent = makeElementEvent(
                            ElementEventType::Input,
                            *activated,
                            event,
                            x,
                            y);
                        changeEvent = makeElementEvent(
                            ElementEventType::Change,
                            *activated,
                            event,
                            x,
                            y);
                    }
                    if (clickEvent) {
                        impl_->options.onElementEvent(*clickEvent);
                    }
                    if (inputEvent) {
                        impl_->options.onElementEvent(*inputEvent);
                    }
                    if (changeEvent) {
                        impl_->options.onElementEvent(*changeEvent);
                    }
                }
            }
            layoutNeeded = layoutNeeded || stateChanged;
            break;
        }
        if (input && isSelectNode(*input)) {
            if (impl_->options.onElementKeyDown) {
                const ElementEvent keyEvent = makeElementEvent(
                    ElementEventType::KeyDown,
                    *input,
                    event,
                    x,
                    y);
                if (impl_->options.onElementKeyDown(keyEvent)) {
                    consumed = true;
                    break;
                }
            }

            const std::vector<Node*> options = selectOptions(*input);
            if (isMultipleSelect(*input)) {
                std::optional<size_t> current = input->highlightedOptionIndex;
                if (!current) {
                    current = input->selectedOptionIndex.or_else(
                        [input] {
                            return enabledSelectOptionFrom(*input, 0, 1);
                        });
                }
                std::optional<size_t> nextOption;
                bool valueChanged = false;
                if (event.ctrlKey && event.key == 'A' && !options.empty()) {
                    const std::optional<size_t> first =
                        enabledSelectOptionFrom(*input, 0, 1);
                    const std::optional<size_t> last =
                        enabledSelectOptionFrom(
                            *input,
                            options.size() - 1,
                            -1);
                    if (first && last) {
                        input->selectAnchorOptionIndex = first;
                        valueChanged = toggleSelectOptionAt(
                            *input,
                            *last,
                            false,
                            true);
                        nextOption = last;
                    }
                    consumed = true;
                } else if (event.key == kSpace && current) {
                    valueChanged = toggleSelectOptionAt(
                        *input,
                        *current,
                        true,
                        false);
                    nextOption = current;
                    consumed = true;
                } else if (event.key == kUp || event.key == kDown) {
                    const int direction = event.key == kUp ? -1 : 1;
                    if (current) {
                        nextOption = adjacentEnabledSelectOption(
                            *input,
                            *current,
                            direction);
                    } else if (!options.empty()) {
                        nextOption = enabledSelectOptionFrom(
                            *input,
                            direction < 0 ? options.size() - 1 : 0,
                            direction);
                    }
                    consumed = true;
                } else if (event.key == kHome && !options.empty()) {
                    nextOption = enabledSelectOptionFrom(*input, 0, 1);
                    consumed = true;
                } else if (event.key == kEnd && !options.empty()) {
                    nextOption = enabledSelectOptionFrom(
                        *input,
                        options.size() - 1,
                        -1);
                    consumed = true;
                }

                if (nextOption && *nextOption < options.size()) {
                    if (event.shiftKey && event.key != kSpace) {
                        valueChanged = toggleSelectOptionAt(
                            *input,
                            *nextOption,
                            event.ctrlKey,
                            true) || valueChanged;
                    }
                    if (input->highlightedOptionIndex != nextOption) {
                        input->highlightedOptionIndex = nextOption;
                        stateChanged = true;
                    }
                    stateChanged = scrollSelectListOptionIntoView(
                        *input,
                        *nextOption) || stateChanged;
                }
                stateChanged = valueChanged || stateChanged;
                if (valueChanged && impl_->options.onElementEvent) {
                    const ElementEvent inputEvent = makeElementEvent(
                        ElementEventType::Input,
                        *input,
                        event,
                        x,
                        y);
                    const ElementEvent changeEvent = makeElementEvent(
                        ElementEventType::Change,
                        *input,
                        event,
                        x,
                        y);
                    impl_->options.onElementEvent(inputEvent);
                    impl_->options.onElementEvent(changeEvent);
                }
                layoutNeeded = layoutNeeded || stateChanged;
                break;
            }

            const std::optional<size_t> current =
                input->selectOpen && input->highlightedOptionIndex
                ? input->highlightedOptionIndex
                : input->selectedOptionIndex;
            std::optional<size_t> nextOption;
            bool commitSelection = false;
            if (event.key == kEscape && input->selectOpen) {
                stateChanged = impl_->closeOpenSelect() || stateChanged;
                consumed = true;
            } else if (event.key == kEnter || event.key == kSpace) {
                if (isSelectListBox(*input)) {
                    nextOption = current;
                    commitSelection = true;
                } else if (input->selectOpen) {
                    nextOption = input->highlightedOptionIndex;
                    commitSelection = true;
                } else {
                    stateChanged =
                        impl_->openSelectControl(*input) || stateChanged;
                }
                consumed = true;
            } else if (event.key == kUp || event.key == kDown) {
                const int direction = event.key == kUp ? -1 : 1;
                if (current) {
                    nextOption = adjacentEnabledSelectOption(
                        *input,
                        *current,
                        direction);
                } else if (!options.empty()) {
                    nextOption = enabledSelectOptionFrom(
                        *input,
                        direction < 0 ? options.size() - 1 : 0,
                        direction);
                }
                commitSelection = !input->selectOpen;
                consumed = true;
            } else if (event.key == kHome && !options.empty()) {
                nextOption = enabledSelectOptionFrom(*input, 0, 1);
                commitSelection = !input->selectOpen;
                consumed = true;
            } else if (event.key == kEnd && !options.empty()) {
                nextOption = enabledSelectOptionFrom(
                    *input,
                    options.size() - 1,
                    -1);
                commitSelection = !input->selectOpen;
                consumed = true;
            }

            if (nextOption && *nextOption < options.size() &&
                !isOptionDisabled(*options[*nextOption])) {
                if (commitSelection) {
                    const bool valueChanged =
                        selectOptionAt(*input, *nextOption);
                    stateChanged = valueChanged || stateChanged;
                    if (input->selectOpen) {
                        stateChanged =
                            impl_->closeOpenSelect() || stateChanged;
                    }
                    if (valueChanged && impl_->options.onElementEvent) {
                        const ElementEvent inputEvent = makeElementEvent(
                            ElementEventType::Input,
                            *input,
                            event,
                            x,
                            y);
                        const ElementEvent changeEvent = makeElementEvent(
                            ElementEventType::Change,
                            *input,
                            event,
                            x,
                            y);
                        impl_->options.onElementEvent(inputEvent);
                        impl_->options.onElementEvent(changeEvent);
                    }
                } else if (input->highlightedOptionIndex != nextOption) {
                    input->highlightedOptionIndex = nextOption;
                    stateChanged = true;
                }
                if (isSelectListBox(*input)) {
                    stateChanged = scrollSelectListOptionIntoView(
                        *input,
                        *nextOption) || stateChanged;
                }
            }
            layoutNeeded = layoutNeeded || stateChanged;
            break;
        }
        if (!isEditableNode(input)) {
            if (event.ctrlKey && impl_->selectedText) {
                switch (event.key) {
                case 'A':
                    stateChanged = selectAllSelectable(*impl_->selectedText) || stateChanged;
                    consumed = stateChanged;
                    break;
                case 'C':
                    if ((impl_->options.writeClipboardContent ||
                         impl_->options.writeClipboardText) &&
                        hasSelectableSelection(*impl_->selectedText)) {
                        const std::string text =
                            selectedSelectableText(*impl_->selectedText);
                        if (impl_->options.writeClipboardContent) {
                            impl_->options.writeClipboardContent(
                                ClipboardContent{
                                    text,
                                    escapeClipboardHtml(text),
                                    {},
                                    {{ClipboardItemType::Text, text, {}}},
                                });
                        } else {
                            impl_->options.writeClipboardText(text);
                        }
                    }
                    consumed = hasSelectableSelection(*impl_->selectedText);
                    break;
                default:
                    break;
                }
                break;
            }
            return false;
        }

        if (impl_->options.onElementKeyDown) {
            Node* target = inputEventTarget(*input);
            const ElementEvent keyEvent = makeElementEvent(
                ElementEventType::KeyDown, *target, event, x, y);
            if (impl_->options.onElementKeyDown(keyEvent)) {
                consumed = true;
                break;
            }
        }
        const bool readOnly = isReadOnlyContentEditable(input);

        if (event.ctrlKey) {
            switch (event.key) {
            case 'A':
                if (contentEditableEditingHost(input)) {
                    stateChanged =
                        impl_->selectAllContentEditable(*input) ||
                        stateChanged;
                } else {
                    stateChanged =
                        selectAllInput(*input) || stateChanged;
                }
                consumed = true;
                break;
            case 'C':
                if (impl_->hasCrossContentEditableSelection()) {
                    const ClipboardContent content =
                        impl_->selectedContentEditableClipboardContent();
                    if (!content.items.empty()) {
                        impl_->writeClipboardContent(content);
                    }
                    consumed = true;
                } else {
                    if (impl_->options.writeClipboardText &&
                        hasInputSelection(*input)) {
                        impl_->options.writeClipboardText(
                            selectedInputText(*input));
                    }
                    consumed = hasInputSelection(*input);
                }
                break;
            case 'X':
                if (readOnly) {
                    if (impl_->hasCrossContentEditableSelection()) {
                        const ClipboardContent content =
                            impl_->selectedContentEditableClipboardContent();
                        if (!content.items.empty()) {
                            impl_->writeClipboardContent(content);
                        }
                    } else if (impl_->options.writeClipboardText &&
                               hasInputSelection(*input)) {
                        impl_->options.writeClipboardText(
                            selectedInputText(*input));
                    }
                    consumed = true;
                    break;
                }
                if (impl_->hasCrossContentEditableSelection()) {
                    const ClipboardContent content =
                        impl_->selectedContentEditableClipboardContent();
                    if (!content.items.empty()) {
                        impl_->writeClipboardContent(content);
                    }
                    textChanged =
                        impl_->eraseCrossContentEditableSelection();
                } else {
                    if (impl_->options.writeClipboardText &&
                        hasInputSelection(*input)) {
                        impl_->options.writeClipboardText(
                            selectedInputText(*input));
                    }
                    textChanged = eraseInputSelection(*input);
                }
                consumed = true;
                break;
            case 'V':
                if (readOnly) {
                    consumed = true;
                    break;
                }
                if (impl_->options.readClipboardContent ||
                    impl_->options.readClipboardText) {
                    if (impl_->hasCrossContentEditableSelection()) {
                        textChanged =
                            impl_->eraseCrossContentEditableSelection();
                        input = impl_->focusedNode;
                    }
                    const ClipboardContent clipboard =
                        readClipboardContent();
                    const std::string text =
                        editableText(*input, clipboard.text);
                    textChanged = insertInputText(*input, text) ||
                                  textChanged;
                }
                consumed = true;
                break;
            case 'Z':
                if (!readOnly) {
                    textChanged = restoreInputUndo(*input);
                }
                consumed = true;
                break;
            default:
                break;
            }
            if (consumed) {
                break;
            }
        }

        switch (event.key) {
        case kBackspace:
            if (readOnly) {
                consumed = true;
                break;
            }
            if (impl_->hasCrossContentEditableSelection()) {
                textChanged =
                    impl_->eraseCrossContentEditableSelection();
                input = impl_->focusedNode;
            } else {
                textChanged = erasePreviousInputChar(*input);
            }
            if (!textChanged && contentEditableEditingHost(input)) {
                textChanged = impl_->erasePreviousContentEditableUnit(*input);
            }
            consumed = true;
            break;
        case kEnter:
            if (readOnly) {
                consumed = true;
                break;
            }
            if (impl_->hasCrossContentEditableSelection()) {
                textChanged =
                    impl_->eraseCrossContentEditableSelection();
                input = impl_->focusedNode;
            }
            if (isTextareaNode(input)) {
                textChanged = insertInputText(*input, "\n") ||
                              textChanged;
                consumed = true;
                break;
            }
            if (contentEditableEditingHost(input)) {
                textChanged =
                    impl_->splitContentEditableTextNode(
                        *input,
                        Impl::ContentEditableSplitMode::NewParagraph) ||
                    textChanged;
                consumed = true;
                break;
            }
            return false;
        case kDelete:
            if (readOnly) {
                consumed = true;
                break;
            }
            if (impl_->hasCrossContentEditableSelection()) {
                textChanged =
                    impl_->eraseCrossContentEditableSelection();
                input = impl_->focusedNode;
            } else {
                textChanged = eraseNextInputChar(*input);
            }
            if (!textChanged && contentEditableEditingHost(input)) {
                textChanged = impl_->eraseNextContentEditableUnit(*input);
            }
            consumed = true;
            break;
        case kLeft: {
            if (!event.shiftKey &&
                impl_->hasCrossContentEditableSelection()) {
                stateChanged =
                    impl_->collapseCrossContentEditableSelection(false) ||
                    stateChanged;
                consumed = true;
                break;
            }
            const size_t previous = event.shiftKey
                ? previousUtf8Index(input->value, input->cursorIndex)
                : (hasInputSelection(*input) ? input->selectionStart : previousUtf8Index(input->value, input->cursorIndex));
            if (previous != input->cursorIndex || hasInputSelection(*input)) {
                if (event.shiftKey) {
                    const size_t anchor = hasInputSelection(*input) ? input->selectionAnchor : input->cursorIndex;
                    stateChanged = setInputSelection(*input, anchor, previous) || stateChanged;
                } else {
                    stateChanged = setInputCursor(*input, previous) || stateChanged;
                }
            } else if (!event.shiftKey && contentEditableEditingHost(input)) {
                stateChanged =
                    impl_->moveAcrossContentEditableBoundary(*input, false) ||
                    stateChanged;
            }
            consumed = true;
            break;
        }
        case kRight: {
            if (!event.shiftKey &&
                impl_->hasCrossContentEditableSelection()) {
                stateChanged =
                    impl_->collapseCrossContentEditableSelection(true) ||
                    stateChanged;
                consumed = true;
                break;
            }
            const size_t next = event.shiftKey
                ? nextUtf8Index(input->value, input->cursorIndex)
                : (hasInputSelection(*input) ? input->selectionEnd : nextUtf8Index(input->value, input->cursorIndex));
            if (next != input->cursorIndex || hasInputSelection(*input)) {
                if (event.shiftKey) {
                    const size_t anchor = hasInputSelection(*input) ? input->selectionAnchor : input->cursorIndex;
                    stateChanged = setInputSelection(*input, anchor, next) || stateChanged;
                } else {
                    stateChanged = setInputCursor(*input, next) || stateChanged;
                }
            } else if (!event.shiftKey && contentEditableEditingHost(input)) {
                stateChanged =
                    impl_->moveAcrossContentEditableBoundary(*input, true) ||
                    stateChanged;
            }
            consumed = true;
            break;
        }
        case kUp:
        case kDown:
            if (event.shiftKey) {
                return false;
            }
            if (impl_->hasCrossContentEditableSelection()) {
                stateChanged =
                    impl_->collapseCrossContentEditableSelection(
                        event.key == kDown) ||
                    stateChanged;
            } else if (hasInputSelection(*input)) {
                stateChanged = setInputCursor(
                                   *input,
                                   event.key == kUp
                                       ? input->selectionStart
                                       : input->selectionEnd) ||
                               stateChanged;
            } else if (isTextareaNode(input) ||
                       contentEditableEditingHost(input)) {
                stateChanged = impl_->moveVertically(
                                   *input, event.key == kDown) ||
                               stateChanged;
            } else {
                return false;
            }
            consumed = true;
            break;
        case kHome:
            if (const size_t target = isTextareaNode(input) ? currentLineStart(input->value, input->cursorIndex) : 0;
                input->cursorIndex != target || hasInputSelection(*input)) {
                if (event.shiftKey) {
                    const size_t anchor = hasInputSelection(*input) ? input->selectionAnchor : input->cursorIndex;
                    stateChanged = setInputSelection(*input, anchor, target) || stateChanged;
                } else {
                    stateChanged = setInputCursor(*input, target) || stateChanged;
                }
            }
            consumed = true;
            break;
        case kEnd:
            if (const size_t target = isTextareaNode(input) ? currentLineEnd(input->value, input->cursorIndex) : input->value.size();
                input->cursorIndex != target || hasInputSelection(*input)) {
                if (event.shiftKey) {
                    const size_t anchor = hasInputSelection(*input) ? input->selectionAnchor : input->cursorIndex;
                    stateChanged = setInputSelection(*input, anchor, target) || stateChanged;
                } else {
                    stateChanged = setInputCursor(*input, target) || stateChanged;
                }
            }
            consumed = true;
            break;
        case kEscape:
            stateChanged = impl_->setFocusedNode(nullptr) || stateChanged;
            layoutNeeded = layoutNeeded || stateChanged;
            consumed = true;
            break;
        default:
            return false;
        }
        break;
    }
    case EventType::TextInput:
        if (!isEditableNode(impl_->focusedNode) || event.text.empty()) {
            return false;
        }
        if (isReadOnlyContentEditable(impl_->focusedNode)) {
            consumed = true;
            break;
        }
        if (impl_->hasCrossContentEditableSelection()) {
            textChanged =
                impl_->eraseCrossContentEditableSelection();
        }
        textChanged = insertInputText(
                          *impl_->focusedNode,
                          editableText(*impl_->focusedNode, event.text)) ||
                      textChanged;
        layoutNeeded = textChanged;
        consumed = true;
        break;
    case EventType::ImeComposition:
        if (!isEditableNode(impl_->focusedNode)) {
            return false;
        }
        if (isReadOnlyContentEditable(impl_->focusedNode)) {
            consumed = true;
            break;
        }
        if (impl_->focusedNode->compositionText != event.text) {
            impl_->focusedNode->compositionText = event.text;
            markTextChanged(*impl_->focusedNode);
            stateChanged = true;
            layoutNeeded = true;
        }
        consumed = true;
        break;
    case EventType::ImeEnd:
        if (!isEditableNode(impl_->focusedNode)) {
            return false;
        }
        if (isReadOnlyContentEditable(impl_->focusedNode)) {
            consumed = true;
            break;
        }
        if (!impl_->focusedNode->compositionText.empty()) {
            impl_->focusedNode->compositionText.clear();
            markTextChanged(*impl_->focusedNode);
            stateChanged = true;
            layoutNeeded = true;
        }
        consumed = true;
        break;
    default:
        return false;
    }

    if (pointerEvent) {
        std::vector<Node*> hovered;
        std::vector<Node*> active;
        collectChain(impl_->hoveredLeaf, hovered);
        if (impl_->mousePressed && impl_->pressedLeaf) {
            collectChain(impl_->pressedLeaf, active);
        }
        if (updateStateTree(*impl_->document.root, hovered, active)) {
            stateChanged = true;
            layoutNeeded = true;
        }
    }
    if (textChanged && impl_->focusedNode && impl_->options.onElementEvent) {
        Node* target = inputEventTarget(*impl_->focusedNode);
        impl_->options.onElementEvent(
            makeElementEvent(ElementEventType::Input, *target, event, x, y));
    }
    if (scrollChanged && scrolledNode && impl_->options.onElementEvent) {
        impl_->options.onElementEvent(makeElementEvent(ElementEventType::Scroll, *scrolledNode, event, x, y));
    }
    layoutNeeded = layoutNeeded || textChanged;
    if ((stateChanged || textChanged) && layoutNeeded) {
        impl_->requestLayout();
    } else if (scrollChanged || stateChanged || textChanged) {
        impl_->dirty = true;
    }
    return consumed;
}

bool Runtime::tick(float deltaSeconds) {
    if (!std::isfinite(deltaSeconds) || deltaSeconds < 0.0f) {
        return impl_->hasPendingAnimationFrame() ||
               impl_->mediaController.needsTicks();
    }

    impl_->animationTimeSeconds += static_cast<double>(deltaSeconds);
    impl_->consumeBitmapImageChanges();
    impl_->advanceAnimations();
    const bool mediaChanged = impl_->mediaController.tick(deltaSeconds);
    if (impl_->mediaController.consumeIntrinsicSizeChange()) {
        impl_->recomputeAndLayout();
    }
    impl_->dirty = mediaChanged || impl_->dirty;
    const bool mediaPending = impl_->mediaController.needsTicks();
    if (mediaPending && impl_->options.requestRedraw) {
        impl_->options.requestRedraw();
    }
    return impl_->hasPendingAnimationFrame() || mediaPending;
}

void Runtime::render(SkCanvas& canvas) {
    const auto traceStart = perf::Trace::now();
    if (!impl_->hasDocument || !impl_->document.root) {
        canvas.clear(impl_->options.clearColor);
        return;
    }
    if (impl_->document.type == DocumentType::Layout) {
        impl_->dirty = false;
        return;
    }

    impl_->renderer.draw(impl_->document, canvas, impl_->width, impl_->height, impl_->effectiveScale());
    impl_->dirty = false;
    perf::Trace::write("skui", "runtime_render", impl_->width, impl_->height, perf::Trace::elapsedMs(traceStart));
}

void Runtime::renderInto(SkCanvas& canvas, const RuntimeRenderRegion& region) {
    const auto traceStart = perf::Trace::now();
    if (impl_->hasDocument &&
        impl_->document.type == DocumentType::Layout) {
        impl_->dirty = false;
        return;
    }
    const SkRect destination = SkRect::MakeXYWH(
        region.x,
        region.y,
        static_cast<float>(impl_->width),
        static_cast<float>(impl_->height));

    canvas.save();
    canvas.clipRect(destination, SkClipOp::kIntersect, false);
    if (region.drawBackground) {
        SkPaint clearPaint;
        clearPaint.setColor(impl_->options.clearColor);
        canvas.drawRect(destination, clearPaint);
    }

    if (impl_->hasDocument && impl_->document.root) {
        canvas.translate(region.x, region.y);
        impl_->renderer.draw(
            impl_->document,
            canvas,
            impl_->width,
            impl_->height,
            impl_->effectiveScale(),
            false);
    }
    canvas.restore();

    impl_->dirty = false;
    perf::Trace::write(
        "skui",
        "runtime_render_into",
        impl_->width,
        impl_->height,
        perf::Trace::elapsedMs(traceStart));
}

void Runtime::setScale(float scale) {
    scale = std::max(0.1f, scale);
    if (std::abs(scale - impl_->options.scale) <= 0.001f) {
        impl_->flushLayout();
        return;
    }

    impl_->options.scale = scale;
    impl_->requestLayout();
}

void Runtime::setTextScale(float textScale) {
    textScale = std::max(0.1f, textScale);
    if (std::abs(textScale - impl_->options.textScale) <= 0.001f) {
        impl_->flushLayout();
        return;
    }

    impl_->options.textScale = textScale;
    impl_->requestLayout();
}

bool Runtime::addClassById(std::string_view id, std::string_view className) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty() || className.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node || hasClass(*node, className)) {
        return false;
    }
    node->classes.emplace_back(className);
    node->attributes["class"] = classAttributeValue(node->classes);
    impl_->requestLayout();
    return true;
}

bool Runtime::removeClassById(std::string_view id, std::string_view className) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty() || className.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return false;
    }
    auto it = std::find(node->classes.begin(), node->classes.end(), className);
    if (it == node->classes.end()) {
        return false;
    }
    node->classes.erase(it);
    if (node->classes.empty()) {
        node->attributes.erase("class");
    } else {
        node->attributes["class"] = classAttributeValue(node->classes);
    }
    impl_->requestLayout();
    return true;
}

bool Runtime::setStyleById(std::string_view id, std::string_view declarations) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return false;
    }
    const auto currentStyle = node->attributes.find("style");
    if (currentStyle != node->attributes.end() &&
        currentStyle->second == declarations) {
        return true;
    }
    node->inlineStyle = {};
    node->inlineImportantStyle = {};
    parseInlineStyle(declarations, node->inlineStyle, node->inlineImportantStyle,
                     impl_->document.cssEnvironment);
    node->attributes["style"] = std::string(declarations);
    impl_->requestLayout();
    return true;
}

bool Runtime::setStylesById(const std::vector<StyleUpdate>& updates) {
    return applyUpdates({updates, {}, {}});
}

bool Runtime::setTextById(std::string_view id, std::string_view text) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return false;
    }
    if (isContentEditableTextNode(*node)) {
        if (node->value == text && node->text.empty()) {
            return true;
        }
        node->value = std::string(text);
        node->text.clear();
        clampInputCursor(*node);
    } else {
        if (node->text == text) {
            return true;
        }
        node->text = std::string(text);
    }
    markTextChanged(*node);
    if (owningSelect(node)) {
        synchronizeSelectStatesAfterMutation(*owningSelect(node));
    }
    impl_->requestLayout();
    return true;
}

bool Runtime::setValueById(std::string_view id, std::string_view value) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!isEditableNode(node) && !isSelectableTextNode(node) &&
        !(node && isSelectNode(*node))) {
        return false;
    }

    if (isSelectNode(*node)) {
        if (setSelectValue(*node, value)) {
            impl_->requestLayout();
        }
        return true;
    }

    if (isSelectableTextNode(node) && !isEditableNode(node)) {
        std::string nextValue(value);
        if (node->value == nextValue) {
            return true;
        }

        node->value = std::move(nextValue);
        markTextChanged(*node);
        node->cursorIndex = std::min(node->cursorIndex, node->value.size());
        node->selectionAnchor = std::min(node->selectionAnchor, node->value.size());
        node->selectionStart = std::min(node->selectionStart, node->value.size());
        node->selectionEnd = std::min(node->selectionEnd, node->value.size());
        impl_->requestLayout();
        return true;
    }

    std::string normalizedValue = editableText(*node, std::string(value));
    if (node->value == normalizedValue) {
        return true;
    }

    node->value = std::move(normalizedValue);
    markTextChanged(*node);
    node->numericValue = 0.0f;
    const char* begin = node->value.data();
    const char* end = node->value.data() + node->value.size();
    std::from_chars(begin, end, node->numericValue);
    node->cursorIndex = std::min(node->cursorIndex, node->value.size());
    node->selectionAnchor = std::min(node->selectionAnchor, node->value.size());
    node->selectionStart = std::min(node->selectionStart, node->value.size());
    node->selectionEnd = std::min(node->selectionEnd, node->value.size());
    node->undoStack.clear();
    clampInputCursor(*node);
    impl_->requestLayout();
    return true;
}

bool Runtime::setTextsById(const std::vector<TextUpdate>& updates) {
    return applyUpdates({{}, updates, {}});
}

bool Runtime::setAttributeById(std::string_view id, std::string_view name, std::string_view value) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty() || name.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return false;
    }
    const std::string normalizedName = lowerAscii(trim(name));
    if (normalizedName.empty()) {
        return false;
    }
    const auto currentValue = node->attributes.find(normalizedName);
    if (currentValue != node->attributes.end() &&
        currentValue->second == value) {
        return true;
    }
    node->attributes[normalizedName] = std::string(value);
    syncNodeAttribute(*node, normalizedName, impl_->document.cssEnvironment);
    synchronizeOwningSelectForAttribute(*node, normalizedName);
    synchronizeCheckableForAttribute(
        *impl_->document.root,
        *node,
        normalizedName);
    if (node->tag == "select" &&
        (normalizedName == "multiple" || normalizedName == "size")) {
        initializeSelectStates(*impl_->document.root);
    }
    if (normalizedName == "contenteditable") {
        prepareContentEditableTree(*node);
    }
    if (normalizedName == "disabled") {
        impl_->clearInteractionForDisabledSubtree(*node);
    }
    impl_->requestLayout();
    return true;
}

bool Runtime::setAttributesById(const std::vector<AttributeUpdate>& updates) {
    return applyUpdates({{}, {}, updates});
}

bool Runtime::applyUpdates(const RuntimeUpdates& updates) {
    if (!impl_->hasDocument || !impl_->document.root ||
        (updates.styles.empty() && updates.texts.empty() && updates.attributes.empty())) {
        return false;
    }
    bool accepted = false;
    bool changed = false;

    for (const StyleUpdate& update : updates.styles) {
        if (update.id.empty()) {
            continue;
        }
        Node* node = findById(*impl_->document.root, update.id);
        if (!node) {
            continue;
        }
        accepted = true;
        const auto currentStyle = node->attributes.find("style");
        if (currentStyle != node->attributes.end() &&
            currentStyle->second == update.declarations) {
            continue;
        }
        node->inlineStyle = {};
        node->inlineImportantStyle = {};
        parseInlineStyle(update.declarations, node->inlineStyle, node->inlineImportantStyle,
                         impl_->document.cssEnvironment);
        node->attributes["style"] = update.declarations;
        changed = true;
    }

    for (const TextUpdate& update : updates.texts) {
        if (update.id.empty()) {
            continue;
        }
        Node* node = findById(*impl_->document.root, update.id);
        if (!node) {
            continue;
        }
        accepted = true;
        if (isContentEditableTextNode(*node)) {
            if (node->value == update.text && node->text.empty()) {
                continue;
            }
            node->value = update.text;
            node->text.clear();
            clampInputCursor(*node);
        } else {
            if (node->text == update.text) {
                continue;
            }
            node->text = update.text;
        }
        markTextChanged(*node);
        if (Node* select = owningSelect(node)) {
            synchronizeSelectStatesAfterMutation(*select);
        }
        changed = true;
    }

    for (const AttributeUpdate& update : updates.attributes) {
        if (update.id.empty() || update.name.empty()) {
            continue;
        }
        Node* node = findById(*impl_->document.root, update.id);
        if (!node) {
            continue;
        }
        const std::string normalizedName = lowerAscii(trim(update.name));
        if (normalizedName.empty()) {
            continue;
        }
        accepted = true;
        const auto currentValue = node->attributes.find(normalizedName);
        if (currentValue != node->attributes.end() &&
            currentValue->second == update.value) {
            continue;
        }
        node->attributes[normalizedName] = update.value;
        syncNodeAttribute(*node, normalizedName, impl_->document.cssEnvironment);
        synchronizeOwningSelectForAttribute(*node, normalizedName);
        synchronizeCheckableForAttribute(
            *impl_->document.root,
            *node,
            normalizedName);
        if (node->tag == "select" &&
            (normalizedName == "multiple" || normalizedName == "size")) {
            initializeSelectStates(*impl_->document.root);
        }
        if (normalizedName == "contenteditable") {
            prepareContentEditableTree(*node);
        }
        if (normalizedName == "disabled") {
            impl_->clearInteractionForDisabledSubtree(*node);
        }
        changed = true;
    }
    if (!changed) {
        return accepted;
    }
    impl_->requestLayout();
    return true;
}

bool Runtime::removeAttributeById(std::string_view id, std::string_view name) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty() || name.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return false;
    }
    const std::string normalizedName = lowerAscii(trim(name));
    if (normalizedName.empty()) {
        return false;
    }
    const auto erased = node->attributes.erase(normalizedName);
    if (erased == 0) {
        return false;
    }
    syncNodeAttribute(*node, normalizedName, impl_->document.cssEnvironment);
    synchronizeOwningSelectForAttribute(*node, normalizedName);
    synchronizeCheckableForAttribute(
        *impl_->document.root,
        *node,
        normalizedName);
    if (node->tag == "select" &&
        (normalizedName == "multiple" || normalizedName == "size")) {
        initializeSelectStates(*impl_->document.root);
    }
    if (normalizedName == "contenteditable") {
        prepareContentEditableTree(*node);
    }
    impl_->requestLayout();
    return true;
}

bool Runtime::appendHtmlById(std::string_view parentId, std::string_view html) {
    if (!impl_->hasDocument || !impl_->document.root || parentId.empty() || html.empty()) {
        return false;
    }
    Node* parent = findById(*impl_->document.root, parentId);
    if (!parent) {
        return false;
    }

    std::vector<std::unique_ptr<Node>> nodes;
    std::vector<StyleRule> rules;
    if (!impl_->loadFragment(html, nodes, rules)) {
        return false;
    }
    if (impl_->hasLayoutPageIdConflict(nodes)) {
        impl_->lastError = "duplicate dynamic <skui-page> id";
        return false;
    }
    for (auto& node : nodes) {
        rebindParents(*node, parent);
        prepareContentEditableTree(*node);
        parent->children.push_back(std::move(node));
    }
    impl_->appendStyleRules(std::move(rules));
    impl_->lastError.clear();
    impl_->finishDocumentMutation();
    return true;
}

bool Runtime::prependHtmlById(std::string_view parentId, std::string_view html) {
    if (!impl_->hasDocument || !impl_->document.root || parentId.empty() || html.empty()) {
        return false;
    }
    Node* parent = findById(*impl_->document.root, parentId);
    if (!parent) {
        return false;
    }

    std::vector<std::unique_ptr<Node>> nodes;
    std::vector<StyleRule> rules;
    if (!impl_->loadFragment(html, nodes, rules)) {
        return false;
    }
    if (impl_->hasLayoutPageIdConflict(nodes)) {
        impl_->lastError = "duplicate dynamic <skui-page> id";
        return false;
    }
    const auto insertAt = parent->children.begin();
    auto current = insertAt;
    for (auto& node : nodes) {
        rebindParents(*node, parent);
        prepareContentEditableTree(*node);
        current = parent->children.insert(current, std::move(node));
        ++current;
    }
    impl_->appendStyleRules(std::move(rules));
    impl_->lastError.clear();
    impl_->finishDocumentMutation();
    return true;
}

bool Runtime::replaceHtmlById(std::string_view id, std::string_view html) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty() || html.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node || !node->parent) {
        return false;
    }
    Node* parent = node->parent;
    const std::optional<size_t> index = childIndex(*parent, *node);
    if (!index) {
        return false;
    }

    std::vector<std::unique_ptr<Node>> nodes;
    std::vector<StyleRule> rules;
    if (!impl_->loadFragment(html, nodes, rules)) {
        return false;
    }
    impl_->clearReferencesTo(*node);
    auto insertAt = parent->children.erase(parent->children.begin() + static_cast<ptrdiff_t>(*index));
    for (auto& replacement : nodes) {
        rebindParents(*replacement, parent);
        prepareContentEditableTree(*replacement);
        insertAt = parent->children.insert(insertAt, std::move(replacement));
        ++insertAt;
    }
    impl_->appendStyleRules(std::move(rules));
    impl_->lastError.clear();
    impl_->finishDocumentMutation();
    return true;
}

bool Runtime::removeElementById(std::string_view id) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node || !node->parent) {
        return false;
    }
    Node* parent = node->parent;
    const std::optional<size_t> index = childIndex(*parent, *node);
    if (!index) {
        return false;
    }

    impl_->clearReferencesTo(*node);
    parent->children.erase(parent->children.begin() + static_cast<ptrdiff_t>(*index));
    (void)impl_->normalizeInlineContentEditableRemoval(*parent, *index);
    impl_->lastError.clear();
    impl_->finishDocumentMutation();
    return true;
}

bool Runtime::prepareVideoById(std::string_view id) {
    return impl_->prepareMediaById(id, "video");
}

bool Runtime::playVideoById(std::string_view id) {
    return impl_->playMediaById(id, "video");
}

bool Runtime::pauseVideoById(std::string_view id) {
    return impl_->pauseMediaById(id, "video");
}

bool Runtime::seekVideoById(std::string_view id, double seconds) {
    return impl_->seekMediaById(id, "video", seconds);
}

bool Runtime::setVideoMutedById(std::string_view id, bool muted) {
    return impl_->setMediaMutedById(id, "video", muted);
}

std::optional<MediaPlaybackState> Runtime::videoStateById(
    std::string_view id) const {
    return impl_->mediaStateById(id, "video");
}

bool Runtime::prepareAudioById(std::string_view id) {
    return impl_->prepareMediaById(id, "audio");
}

bool Runtime::playAudioById(std::string_view id) {
    return impl_->playMediaById(id, "audio");
}

bool Runtime::pauseAudioById(std::string_view id) {
    return impl_->pauseMediaById(id, "audio");
}

bool Runtime::seekAudioById(std::string_view id, double seconds) {
    return impl_->seekMediaById(id, "audio", seconds);
}

bool Runtime::setAudioMutedById(std::string_view id, bool muted) {
    return impl_->setMediaMutedById(id, "audio", muted);
}

std::optional<MediaPlaybackState> Runtime::audioStateById(
    std::string_view id) const {
    return impl_->mediaStateById(id, "audio");
}

bool Runtime::insertHtmlAtSelection(std::string_view editingHostId,
                                    std::string_view html) {
    if (!impl_->hasDocument || !impl_->document.root ||
        editingHostId.empty() || html.empty()) {
        return false;
    }
    Node* host = findById(*impl_->document.root, editingHostId);
    if (!host || !isContentEditableEditingHost(*host)) {
        impl_->lastError = "insertHtmlAtSelection target is not an editing host";
        return false;
    }

    std::vector<std::unique_ptr<Node>> nodes;
    std::vector<StyleRule> rules;
    if (!impl_->loadFragment(html, nodes, rules) || nodes.empty()) {
        return false;
    }
    if (impl_->hasCrossContentEditableSelection()) {
        if (contentEditableEditingHost(
                impl_->contentEditableSelectionAnchor) != host ||
            !impl_->eraseCrossContentEditableSelection()) {
            impl_->lastError =
                "failed to replace the current cross-container selection";
            return false;
        }
    }

    Node* target = impl_->focusedNode;
    if (!target || contentEditableEditingHost(target) != host) {
        target = impl_->editingTargetAtPoint(
            host,
            Impl::visualX(*host) + host->layout.w,
            Impl::visualY(*host) + host->layout.h);
    }
    if (!target || target == host || !target->parent) {
        impl_->lastError =
            "insertHtmlAtSelection requires a text container inside the editing host";
        return false;
    }

    impl_->appendStyleRules(std::move(rules));
    if (!impl_->splitContentEditableTextNode(
            *target,
            Impl::ContentEditableSplitMode::InlineInsertion,
            std::move(nodes))) {
        impl_->lastError = "failed to insert HTML at the current selection";
        return false;
    }
    impl_->lastError.clear();
    return true;
}

bool Runtime::collapseSelection(std::string_view nodeId, size_t offset) {
    if (!impl_->hasDocument || !impl_->document.root || nodeId.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, nodeId);
    if (!isEditableNode(node)) {
        return false;
    }
    const bool focusChanged = impl_->setFocusedNode(node);
    const bool selectionChanged = setInputCursor(*node, offset);
    if (focusChanged || selectionChanged) {
        impl_->requestLayout();
    }
    return true;
}

bool Runtime::setSelectionBaseAndExtent(std::string_view anchorNodeId,
                                        size_t anchorOffset,
                                        std::string_view focusNodeId,
                                        size_t focusOffset) {
    if (!impl_->hasDocument || !impl_->document.root ||
        anchorNodeId.empty() || focusNodeId.empty()) {
        return false;
    }
    Node* anchorNode = findById(*impl_->document.root, anchorNodeId);
    Node* focusNode = findById(*impl_->document.root, focusNodeId);
    if (!isEditableNode(anchorNode) || !isEditableNode(focusNode)) {
        return false;
    }
    const bool selectionChanged = impl_->setEditingSelection(
        *anchorNode,
        anchorOffset,
        *focusNode,
        focusOffset);
    if (selectionChanged) {
        impl_->requestLayout();
    }
    return selectionChanged ||
           (anchorNode == focusNode &&
            anchorNode->selectionAnchor ==
                clampUtf8Index(anchorNode->value, anchorOffset) &&
            anchorNode->cursorIndex ==
                clampUtf8Index(anchorNode->value, focusOffset));
}

bool Runtime::setVisibleById(std::string_view id, bool visible) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return false;
    }
    const auto currentStyle = node->attributes.find("style");
    const std::string_view declarations =
        currentStyle == node->attributes.end()
            ? std::string_view{}
            : std::string_view(currentStyle->second);
    const std::string nextStyle = styleWithDisplay(declarations, visible);
    if (currentStyle != node->attributes.end() &&
        currentStyle->second == nextStyle) {
        return true;
    }
    node->attributes["style"] = nextStyle;
    syncNodeAttribute(*node, "style", impl_->document.cssEnvironment);
    impl_->lastError.clear();
    impl_->finishDocumentMutation();
    return true;
}

bool Runtime::setConsumesEventsById(std::string_view id, bool consumesEvents) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return false;
    }
    const auto currentStyle = node->attributes.find("style");
    const std::string_view declarations =
        currentStyle == node->attributes.end()
            ? std::string_view{}
            : std::string_view(currentStyle->second);
    const std::string nextStyle =
        styleWithPointerEvents(declarations, consumesEvents);
    if (currentStyle != node->attributes.end() &&
        currentStyle->second == nextStyle) {
        return true;
    }
    node->attributes["style"] = nextStyle;
    syncNodeAttribute(*node, "style", impl_->document.cssEnvironment);
    impl_->lastError.clear();
    impl_->finishDocumentMutation();
    return true;
}

bool Runtime::setScrollOffsetById(std::string_view id, float scrollX, float scrollY) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty() ||
        !std::isfinite(scrollX) || !std::isfinite(scrollY)) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node || !isProgrammaticScrollContainer(*node)) {
        return false;
    }

    std::vector<Node*> scrolledNodes;
    if (setNodeScrollOffset(*node, scrollX, scrollY)) {
        scrolledNodes.push_back(node);
    }
    impl_->finishProgrammaticScroll(scrolledNodes);
    return true;
}

bool Runtime::scrollToBottomById(std::string_view id) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node || !allowsProgrammaticScrollY(*node)) {
        return false;
    }

    if (impl_->updateDepth > 0) {
        impl_->queueScrollToBottom(id);
        return true;
    }

    std::vector<Node*> scrolledNodes;
    if (setNodeScrollOffset(*node, node->scrollX, scrollMaxY(*node))) {
        scrolledNodes.push_back(node);
    }
    impl_->finishProgrammaticScroll(scrolledNodes);
    return true;
}

bool Runtime::scrollById(std::string_view id, float deltaX, float deltaY) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty() ||
        !std::isfinite(deltaX) || !std::isfinite(deltaY)) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node || !isProgrammaticScrollContainer(*node)) {
        return false;
    }

    std::vector<Node*> scrolledNodes;
    if (setNodeScrollOffset(
            *node,
            node->scrollX + deltaX,
            node->scrollY + deltaY)) {
        scrolledNodes.push_back(node);
    }
    impl_->finishProgrammaticScroll(scrolledNodes);
    return true;
}

bool Runtime::scrollIntoViewById(std::string_view id) {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return false;
    }

    std::vector<Node*> scrolledNodes;
    impl_->scrollElementIntoView(*node, scrolledNodes);
    impl_->finishProgrammaticScroll(scrolledNodes);
    return true;
}

std::optional<ScrollState> Runtime::scrollStateById(std::string_view id) const {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return std::nullopt;
    }
    const Node* node = findById(*impl_->document.root, id);
    if (!node || !isProgrammaticScrollContainer(*node)) {
        return std::nullopt;
    }
    return scrollStateForNode(*node);
}

std::optional<std::string> Runtime::textContentById(std::string_view id) const {
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return std::nullopt;
    }
    const Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return std::nullopt;
    }
    return textContent(*node);
}

std::vector<std::string> Runtime::childElementIdsById(
    std::string_view id) const {
    std::vector<std::string> ids;
    if (!impl_->hasDocument || !impl_->document.root || id.empty()) {
        return ids;
    }
    const Node* node = findById(*impl_->document.root, id);
    if (!node) {
        return ids;
    }
    ids.reserve(node->children.size());
    for (const auto& child : node->children) {
        ids.push_back(child->id);
    }
    return ids;
}

Selection Runtime::selection() const {
    Selection result;
    const std::optional<Impl::OrderedContentEditableSelection>
        orderedSelection = impl_->orderedContentEditableSelection();
    if (orderedSelection.has_value()) {
        result.anchorNodeId =
            impl_->contentEditableSelectionAnchor->id;
        result.anchorOffset =
            impl_->contentEditableSelectionAnchorOffset;
        result.focusNodeId =
            impl_->contentEditableSelectionFocus->id;
        result.focusOffset =
            impl_->contentEditableSelectionFocusOffset;
        result.rangeCount = 1;
        Range range;
        range.startContainerId = orderedSelection->nodes[
            orderedSelection->startNodeIndex]->id;
        range.startOffset = orderedSelection->startOffset;
        range.endContainerId = orderedSelection->nodes[
            orderedSelection->endNodeIndex]->id;
        range.endOffset = orderedSelection->endOffset;
        range.collapsed = false;
        result.range = std::move(range);
        return result;
    }

    const Node* node = impl_->focusedNode;
    if (!isEditableNode(node)) {
        return result;
    }
    result.anchorNodeId = node->id;
    result.anchorOffset = node->selectionAnchor;
    result.focusNodeId = node->id;
    result.focusOffset = node->cursorIndex;
    result.rangeCount = 1;
    Range range;
    range.startContainerId = node->id;
    range.startOffset = node->selectionStart;
    range.endContainerId = node->id;
    range.endOffset = node->selectionEnd;
    range.collapsed = node->selectionStart == node->selectionEnd;
    result.range = std::move(range);
    return result;
}

std::optional<LayoutRect> Runtime::editingCaretRect() const {
    if (!impl_->hasDocument || !impl_->focusedNode) {
        return std::nullopt;
    }
    const std::optional<Rect> caret =
        impl_->renderer.inputCaretRect(*impl_->focusedNode);
    if (!caret.has_value()) {
        return std::nullopt;
    }
    const float offsetX =
        Impl::visualX(*impl_->focusedNode) - impl_->focusedNode->layout.x;
    const float offsetY =
        Impl::visualY(*impl_->focusedNode) - impl_->focusedNode->layout.y;
    return LayoutRect{
        caret->x + offsetX,
        caret->y + offsetY,
        caret->w,
        caret->h,
    };
}

ClipboardContent Runtime::readClipboardContent() {
    ClipboardContent content;
    if (impl_->options.readClipboardContent) {
        content = impl_->options.readClipboardContent();
    } else if (impl_->options.readClipboardText) {
        content.text = impl_->options.readClipboardText();
    }

    if (content.items.empty() && !content.html.empty()) {
        std::string error;
        if (!impl_->parser.parseClipboardHtml(
                content.html, content.items, error)) {
            impl_->lastError = std::move(error);
        }
    }
    if (shouldPreferPlainClipboardUrl(content)) {
        content.items.clear();
        content.items.push_back({
            ClipboardItemType::Text,
            trim(content.text),
            {},
        });
    }
    if (content.items.empty() && !content.text.empty()) {
        content.items.push_back(
            {ClipboardItemType::Text, content.text, {}});
    }
    if (content.items.empty() && !content.filePaths.empty()) {
        for (const std::string& filePath : content.filePaths) {
            content.items.push_back(
                {ClipboardItemType::File, {}, filePath});
        }
    }
    if (content.text.empty()) {
        for (const ClipboardItem& item : content.items) {
            content.text += item.text;
        }
    }
    return content;
}

bool Runtime::hasClassById(std::string_view id, std::string_view className) const {
    if (!impl_->hasDocument || !impl_->document.root || id.empty() || className.empty()) {
        return false;
    }
    const Node* node = findById(*impl_->document.root, id);
    return node && hasClass(*node, className);
}

void Runtime::setElementEventCallback(ElementEventCallback callback) {
    impl_->options.onElementEvent = std::move(callback);
}

void Runtime::setElementKeyDownCallback(ElementKeyDownCallback callback) {
    impl_->options.onElementKeyDown = std::move(callback);
}

bool Runtime::renderToBgraPixels(uint32_t* pixels, int width, int height, size_t rowBytes, float dpiScale) {
    width = std::max(1, width);
    height = std::max(1, height);
    dpiScale = std::max(0.1f, dpiScale);
    if (!pixels || rowBytes < static_cast<size_t>(width) * sizeof(uint32_t)) {
        impl_->lastError = "invalid renderToBgraPixels arguments";
        return false;
    }
    if (impl_->hasDocument &&
        impl_->document.type == DocumentType::Layout) {
        impl_->lastError = "layout documents do not render pixels";
        return false;
    }

    const SkImageInfo info = SkImageInfo::Make(width,
                                               height,
                                               kBGRA_8888_SkColorType,
                                               kPremul_SkAlphaType);
    sk_sp<SkSurface> surface = SkSurfaces::WrapPixels(info, pixels, rowBytes);
    if (!surface) {
        impl_->lastError = "failed to create offscreen Skia surface";
        return false;
    }

    resize(width, height, dpiScale);
    render(*surface->getCanvas());
    return true;
}

int Runtime::width() const {
    return impl_->width;
}

int Runtime::height() const {
    return impl_->height;
}

float Runtime::dpiScale() const {
    return impl_->dpiScale;
}

float Runtime::scale() const {
    return impl_->userScale();
}

float Runtime::textScale() const {
    return impl_->textScale();
}

float Runtime::effectiveScale() const {
    return impl_->effectiveScale();
}

MemoryStats Runtime::memoryStats() const {
    MemoryStats stats = impl_->renderer.memoryStats();
    if (impl_->document.root) {
        stats.domNodeCount = countDomNodes(*impl_->document.root);
    }
    return stats;
}

std::string Runtime::memoryReport() const {
    const MemoryStats stats = memoryStats();
    const BitmapMemoryStats& bitmaps = stats.bitmapImages;
    std::ostringstream output;
    output << "SkiaUI Memory Report\n"
           << "Bitmap cache: " << formatMemoryBytes(bitmaps.cacheBytes)
           << " / " << formatMemoryBytes(bitmaps.budgetBytes) << '\n'
           << "Peak bitmap cache: "
           << formatMemoryBytes(bitmaps.peakCacheBytes) << '\n'
           << "Displayed bitmap working set: "
           << formatMemoryBytes(bitmaps.displayedBytes) << '\n'
           << "Bitmap entries: " << bitmaps.cacheEntryCount
           << " (loading=" << bitmaps.loadingImageCount
           << ", ready=" << bitmaps.readyImageCount
           << ", failed=" << bitmaps.failedImageCount << ")\n"
           << "Displayed bitmap nodes: " << bitmaps.displayedImageCount << '\n'
           << "Bitmap cache lookups: hits=" << bitmaps.cacheHitCount
           << ", misses=" << bitmaps.cacheMissCount << '\n'
           << "Bitmap decodes: " << bitmaps.decodeCount
           << ", evictions=" << bitmaps.evictionCount << '\n'
           << "DOM nodes: " << stats.domNodeCount << '\n'
           << "Text cache entries: " << stats.textCacheEntryCount << '\n'
           << "Text line cache entries: "
           << stats.textLineCacheEntryCount << '\n'
           << "SVG file cache entries: " << stats.svgFileCacheEntryCount << '\n'
           << "SVG DOM cache entries: " << stats.svgDomCacheEntryCount;
    return output.str();
}

Cursor Runtime::cursor() const {
    return impl_->currentCursor;
}

bool Runtime::dirty() const {
    impl_->consumeBitmapImageChanges();
    return impl_->dirty;
}

std::optional<DocumentType> Runtime::documentType() const {
    if (!impl_->hasDocument) {
        return std::nullopt;
    }
    return impl_->document.type;
}

std::optional<LayoutSize> Runtime::contentSize() const {
    if (!impl_->hasDocument || !impl_->document.root ||
        impl_->document.type != DocumentType::Page) {
        return std::nullopt;
    }
    impl_->consumeBitmapImageChanges();
    LayoutSize contentSize;
    expandIntrinsicContentSize(
        *impl_->document.root, impl_->document.root->layout, contentSize);
    return contentSize;
}

bool Runtime::setLayoutPageIntrinsicSize(std::string_view id,
                                         float width,
                                         float height) {
    if (!impl_->hasDocument || !impl_->document.root ||
        impl_->document.type != DocumentType::Layout || id.empty() ||
        !std::isfinite(width) || !std::isfinite(height) ||
        width <= 0.0f || height <= 0.0f) {
        return false;
    }
    Node* node = findById(*impl_->document.root, id);
    if (!node || node->tag != "skui-page") {
        return false;
    }
    if (node->intrinsicWidth == width && node->intrinsicHeight == height) {
        return false;
    }
    node->intrinsicWidth = width;
    node->intrinsicHeight = height;
    impl_->requestLayout();
    return true;
}

std::vector<LayoutPageSnapshot> Runtime::layoutPageSnapshots() const {
    std::vector<LayoutPageSnapshot> snapshots;
    if (!impl_->hasDocument || !impl_->document.root ||
        impl_->document.type != DocumentType::Layout) {
        return snapshots;
    }

    collectLayoutPageSnapshots(
        impl_->document,
        *impl_->document.root,
        LayoutSnapshotTraversal{},
        snapshots);
    return snapshots;
}

std::string Runtime::lastError() const {
    return impl_->lastError;
}

void Runtime::clearDirty() {
    impl_->dirty = false;
}

}  // namespace skui
