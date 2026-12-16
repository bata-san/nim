#pragma once
#include "nim/render/gpu.hpp"
#include "nim/core/package_manager.hpp"
#include "ui_text.hpp"
#include "imgui.h"
#include <future>
#include <memory>
#include <string>
#include <unordered_map>

namespace nim {

class TextureBrowser {
    struct Request {
        TagHash tag;
        int slice; // -1 for the thumbnail
        uint64_t key() const { return (uint64_t(tag.value) << 32) | uint32_t(slice); }
    };
    struct Image {
        Request req;
        Texture pixels;
        unsigned layers = 1;
        std::string error;
        ComPtr<ID3D12Resource> resource;
        uint64_t epoch = 0;
    };
    std::shared_ptr<PackageManager> reader;
    std::future<std::vector<Image>> pending;
    std::unordered_map<uint64_t, Image> cache;
    std::vector<TagHash> filtered;
    char query[32]{};
    int selected = -1, slice = 0;
    bool alpha = false;

    static Image read(PackageManager& pm, Request req) {
        Image image{req};
        try {
            const unsigned cap = req.slice < 0 ? 160 : 0;
            auto t = load_texture(pm, req.tag, cap);
            image.layers = std::max<unsigned>({1, t.array_size, t.depth});
            image.pixels = texture_slice(t, std::max(0, req.slice), cap);
            // ImGui writes display values directly, so sample sRGB files without linearization.
            auto& f = image.pixels.dxgi_format;
            if (f == 29 || f == 72 || f == 75 || f == 78 || f == 99) --f;
        } catch (const std::exception& e) { image.error = e.what(); }
        return image;
    }

    void publish(Gpu& gpu) {
        if (!pending.valid() || pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        bool uploaded = false;
        for (auto& image : pending.get()) {
            if (image.error.empty()) {
                try {
                    image.resource = gpu.texture(image.pixels);
                    uploaded = true;
                } catch (const std::exception& e) { image.error = e.what(); }
                std::vector<uint8_t>().swap(image.pixels.data);
            }
            image.epoch = gpu.epoch();
            cache.insert_or_assign(image.req.key(), std::move(image));
        }
        if (uploaded) gpu.submit();
    }

    void display(Gpu& gpu, Image& image, ImVec2 p, ImVec2 size) {
        image.epoch = gpu.epoch();
        auto* dl = ImGui::GetWindowDrawList();
        if (!image.resource) {
            dl->AddText(p, IM_COL32(245,130,110,255), "!");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", image.error.c_str());
            return;
        }
        const auto& t = image.pixels;
        const float scale = std::min(size.x / t.width, size.y / t.height);
        const ImVec2 half{t.width * scale * .5f, t.height * scale * .5f};
        const ImVec2 c{p.x + size.x*.5f, p.y + size.y*.5f};
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT(t.dxgi_format);
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        const bool gray = t.dxgi_format == 80 || t.dxgi_format == 61;
        // Packed masks are frequently transparent. Show RGB and alpha independently.
        srv.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
            alpha ? 3 : 0, alpha ? 3 : (gray ? 0 : 1), alpha ? 3 : (gray ? 0 : 2),
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
        auto idx = gpu.transient_descriptors(1);
        gpu.device()->CreateShaderResourceView(image.resource.Get(), &srv, gpu.srv().cpu(idx));
        dl->AddImage(ImTextureID(gpu.srv().gpu(idx).ptr), {c.x-half.x,c.y-half.y}, {c.x+half.x,c.y+half.y});
    }

public:
    void draw(Gpu& gpu, PackageManager& pm, const std::vector<TagHash>& tags, float sc) {
        publish(gpu);
        std::vector<Request> batch;
        ImGui::SetNextItemWidth(210*sc);
        bool changed = ImGui::InputTextWithHint("##imagefilter", "Tag ID", query, sizeof(query));
        if (changed || !reader) {
            if (!reader) reader = pm.fork();
            filtered.clear();
            std::string term(query);
            for (auto& c : term) if (c >= 'a' && c <= 'f') c -= 32;
            if (term.starts_with("0x") || term.starts_with("0X")) term.erase(0,2);
            for (auto tag : tags) if (term.empty() || tag.str().contains(term)) filtered.push_back(tag);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%zu / %zu", filtered.size(), tags.size());
        ImGui::SameLine();
        ImGui::Checkbox("Alpha", &alpha);
        ImGui::BeginChild("##pictures");
        if (changed) ImGui::SetScrollY(0);
        const float gap = 10*sc, width = std::max(1.f, ImGui::GetContentRegionAvail().x);
        const int cols = std::max(1, int((width+gap)/(156*sc+gap)));
        const float side = (width+gap)/cols-gap;
        const float height = side + ImGui::GetTextLineHeightWithSpacing();
        const float pitch = height + ImGui::GetStyle().ItemSpacing.y;
        bool open = false;
        ImGuiListClipper clip;
        clip.Begin((int(filtered.size())+cols-1)/cols, pitch);
        while (clip.Step()) for (int row=clip.DisplayStart; row<clip.DisplayEnd; ++row) {
            for (int x=0; x<cols; ++x) {
                const int i = row*cols+x;
                if (i >= int(filtered.size())) break;
                if (x) ImGui::SameLine(0,gap);
                Request req{filtered[i],-1};
                const auto id = req.tag.str();
                auto p = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton(id.c_str(),{side,height})) {
                    selected = i;
                    slice = 0;
                    open = true;
                }
                auto* dl = ImGui::GetWindowDrawList();
                bool hover = ImGui::IsItemHovered();
                dl->AddRectFilled(p,{p.x+side,p.y+side},IM_COL32(29,30,34,255),4*sc);
                auto it = cache.find(req.key());
                if (it != cache.end()) display(gpu,it->second,p,{side,side});
                else if (batch.size()<8) batch.push_back(req);
                dl->AddText({p.x,p.y+side+2*sc},ImGui::GetColorU32(hover ? ImGuiCol_Text : ImGuiCol_TextDisabled),id.c_str());
            }
        }
        ImGui::EndChild();
        if (open) ImGui::OpenPopup("##picture");
        const auto* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowSize({vp->WorkSize.x*.84f,vp->WorkSize.y*.86f});
        ImGui::SetNextWindowPos(vp->GetCenter(),ImGuiCond_Always,{.5f,.5f});
        bool visible = true;
        if (ImGui::BeginPopupModal("##picture",&visible,ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings)) {
            if (ImGui::IsKeyPressed(ImGuiKey_Escape) || selected < 0 || selected >= int(filtered.size()))
                ImGui::CloseCurrentPopup();
            else {
                const int step = int(ImGui::IsKeyPressed(ImGuiKey_RightArrow))-int(ImGui::IsKeyPressed(ImGuiKey_LeftArrow));
                if (step) {
                    selected = std::clamp(selected+step,0,int(filtered.size())-1);
                    slice = 0;
                }
                Request req{filtered[selected],slice};
                if (ImGui::Button(req.tag.str().c_str())) ImGui::SetClipboardText(req.tag.str().c_str());
                ImGui::SameLine();
                ImGui::Checkbox("Alpha", &alpha);
                auto it = cache.find(req.key());
                if (it == cache.end()) {
                    batch = {req};
                    ImGui::TextUnformatted(ui::tr(ui::S::Loading));
                } else {
                    auto& img = it->second;
                    ImGui::SameLine();
                    ImGui::Text("%u x %u",unsigned(img.pixels.width),unsigned(img.pixels.height));
                    if (img.layers > 1) {
                        ImGui::SameLine();
                        ImGui::SetNextItemWidth(160*sc);
                        ImGui::SliderInt("##slice",&slice,0,int(img.layers)-1);
                    }
                    if (!img.error.empty()) ImGui::TextWrapped("%s",img.error.c_str());
                    else {
                        auto p = ImGui::GetCursorScreenPos(), size = ImGui::GetContentRegionAvail();
                        ImGui::Dummy(size);
                        display(gpu,img,p,size);
                    }
                }
            }
            ImGui::EndPopup();
        }
        const bool trim = cache.size() > 256;
        std::erase_if(cache,[&](const auto& entry) {
            const auto& img = entry.second;
            return (img.req.slice >= 0 || trim) && gpu.epoch_done(img.epoch);
        });
        if (!pending.valid() && !batch.empty()) {
            pending = std::async(std::launch::async,[pm=reader,jobs=std::move(batch)] {
                std::vector<Image> result;
                for (auto req : jobs) result.push_back(read(*pm,req));
                return result;
            });
        }
    }
};
} // namespace nim
