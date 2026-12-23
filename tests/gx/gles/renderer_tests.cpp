#include "starlet/gx/gles/renderer.hpp"
#include "draw_fixture.hpp"
#include "jfw_clear_fixture.hpp"
#include <GLES3/gl31.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <iostream>
#include <mutex>
#include <memory>
#include <set>
#include <future>
#include <functional>
#include <deque>
#include <condition_variable>
#include <chrono>
#include <functional>
#include <thread>
#include <map>

namespace fake {
extern bool track_uniforms;
extern std::array<GLboolean, 4> color_mask;
extern unsigned alpha_only_draws;
extern GLenum alpha_only_depth_func, depth_func;
extern GLboolean alpha_only_depth_mask, depth_mask;
extern bool alpha_only_blend;
extern std::array<double, 4> alpha_only_constant;
extern std::set<GLenum> enabled;
extern unsigned uniform_updates, negative_uniform_updates, transform_uploads;
extern starlet::gx::TransformUniforms uploaded_transform;
extern std::vector<unsigned char> submitted_vertices, split_vertices;
extern std::vector<std::uint32_t> split_indices;
extern unsigned split_draws, static_buffer_uploads, split_misaligned;
extern GLenum submitted_index_type;
extern std::vector<std::uint16_t> submitted_indices;
extern unsigned submitted_index_count;
extern GLuint current_program;
extern std::map<std::pair<GLuint,std::string>,GLint> uniform_locations;
extern std::map<GLint,std::array<double,4>> uniform_values;
extern GLenum error;
extern std::atomic<GLenum> wait_result;
extern std::atomic<int> timeouts_before_signal;
extern GLboolean links;
extern bool map_pattern;
extern int read_pattern_row;
extern unsigned blits;
extern GLuint blit_source, blit_destination;
extern std::array<GLint, 4> blit_rect, viewport, scissor, clear_scissor, last_ivec4;
extern unsigned clears, uploads, draws, draw_first, sampler_seen, pack_seen, unpack_seen, pack_pbo_seen, unpack_pbo_seen;
extern std::size_t pack_required, unpack_required;
extern std::map<GLuint, GLuint> color_attachments;
extern std::map<GLuint, GLuint> depth_attachments;
extern unsigned uniform_ranges, read_pixels, draws_at_read;
extern std::thread::id read_thread;
extern unsigned dispatches;
extern const char* renderer_name;
extern unsigned instanced_draws, instance_count;
extern GLintptr instance_offset;
extern GLsizeiptr instance_size;
extern std::vector<unsigned char> uniform_bytes;
extern std::map<GLuint, std::pair<GLintptr, GLsizeiptr>> uniform_bindings;
extern std::array<GLuint, 4> matrix_latches;
extern GLint uniform_alignment;
extern GLsizeiptr element_bytes;
extern std::vector<std::string> shader_sources, extensions;
extern std::set<GLuint> deleted_programs;
extern std::vector<GLenum> invalidated;
extern std::vector<GLuint> invalidated_framebuffers, invalidated_textures;
extern unsigned scissored_clears;
extern GLenum depth_func;
extern GLboolean depth_mask, depth_test;
extern unsigned texture_copies;
extern std::vector<GLsync> fences, waited_fences, server_waited_fences;
extern std::vector<GLuint> blit_targets, array_targets;
extern unsigned draws_at_blit;
extern unsigned clears_at_blit;
extern std::map<GLuint, std::array<GLint, 4>> swizzles;
extern GLuint copy_source, copy_texture, array_framebuffer, draw_texture;
extern std::vector<std::pair<GLuint, std::array<GLint, 4>>> array_draws;
extern std::array<GLint, 4> copy_rect;
extern GLint draw_buffer_limit;
extern std::vector<std::array<GLint, 2>> last_ivec2s;
} // namespace fake
using namespace starlet::gx;
using namespace starlet::gx::test;
namespace {
template <class Function> void rejects(Function action, const char *message) {
    bool threw = false;
    try {
        action();
    } catch (const std::exception &) {
        threw = true;
    }
    check(threw, message);
}
void clip_disabled_draw_behind_eye() {
    Fixture f;auto captured=f.capture();const auto base=packet(captured);
    auto transform=base.transform->pipeline;transform.clipping_disabled=true;transform.orthographic=false;
    auto uniforms=base.transform->uniforms;uniforms.position[2][3]=10;
    auto behind=base;
    behind.transform=std::make_shared<TransformSnapshot>(TransformSnapshot{transform,uniforms,base.transform->state_revision});
    GlesRenderer renderer;const auto before=fake::draws;
    renderer.draw(behind);
    check(fake::draws==before && !renderer.failed(),"a clip-disabled draw behind the eye submits nothing and latches no error");
    renderer.draw(base);
    check(fake::draws==before+1 && !renderer.failed(),"drawing continues after a draw behind the eye");
    uniforms.position[2]={0,.1f,1,-15};
    auto crossing=base;
    crossing.transform=std::make_shared<TransformSnapshot>(TransformSnapshot{transform,uniforms,base.transform->state_revision});
    renderer.draw(crossing);
    check(fake::draws==before+2 && !renderer.failed(),"a clip-disabled draw crossing the eye plane is submitted for GLES to clip");
}
void adjacent_draw_batches() {
    Fixture f;auto captured=f.capture();const auto first=packet(captured);
    std::array<DrawPacket,3> draws{{first,first,first}};
    GlesRenderer renderer;const auto before=fake::draws;
    renderer.draw_batch(draws.data(),2);
    check(renderer.stats().draws==2 && renderer.stats().submissions==1 && fake::draws==before+1,"compatible adjacent triangles share one submission");
    const std::vector<std::uint16_t> expected{0,1,2,0,2,3,4,5,6,4,6,7};
    check(fake::submitted_indices==expected && fake::submitted_index_count==12,"batched indices preserve primitive order and vertex offsets");
    const auto& vertices=fake::submitted_vertices;
    check(vertices.size()==8*132 && std::equal(vertices.begin(),vertices.begin()+4*132,vertices.begin()+4*132),"original vertex bytes are duplicated exactly, without transform approximation");
    auto uniforms=first.tev->uniforms;uniforms.alpha_reference[0]=47;
    draws[1].tev=std::make_shared<const TevMaterial>(TevMaterial{first.tev->pipeline,uniforms,first.tev->state_revision});
    renderer.draw_batch(draws.data(),3);
    check(renderer.stats().draws==5 && renderer.stats().submissions==4,"uniform change and restoration split groups without sorting");
    std::fill(f.memory.bytes.begin(),f.memory.bytes.end(),0x42);auto changed=f.capture();
    draws={first,packet(changed),first};renderer.draw_batch(draws.data(),3);
    check(renderer.stats().submissions==7,"changed image and restored owned snapshot cannot merge");
    f.bp(0x83,1);auto sampler=f.capture();draws={packet(changed),packet(sampler),packet(changed)};
    renderer.draw_batch(draws.data(),3);check(renderer.stats().submissions==10,"sampler changes preserve sampling boundaries");
    auto transform=first.transform->uniforms;transform.position[0][3]+=1;
    auto moved=first;moved.transform=std::make_shared<const TransformSnapshot>(TransformSnapshot{first.transform->pipeline,transform,first.transform->state_revision});
    draws={first,moved,first};renderer.draw_batch(draws.data(),3);
    check(renderer.stats().submissions==13,"matrix changes cannot merge");
    Fixture scissor;scissor.bp(0x20,(492u<<12)|467u);scissor.bp(0x21,(591u<<12)|516u);auto clipped=scissor.capture();
    draws={first,packet(clipped),first};renderer.draw_batch(draws.data(),3);
    check(renderer.stats().submissions==16,"raster rectangles preserve boundaries");
    Fixture equal;equal.bp(0xfe,0xffffff);auto same=equal.capture();
    draws={first,packet(same),first};renderer.draw_batch(draws.data(),3);
    check(renderer.stats().submissions==17,"equal owned state can merge across distinct decoder revisions");
    renderer.draw_batch(nullptr,0);
    const auto submitted=fake::draws;
    rejects([&]{renderer.draw_batch(nullptr,1);},"null nonempty batch rejects");
    rejects([&]{renderer.draw_batch(draws.data(),4097);},"batch bound checked before array access");
    draws[1]={};rejects([&]{renderer.draw_batch(draws.data(),2);},"invalid later packet rejects entire batch before driver mutation");
    check(fake::draws==submitted,"failed batch validation submits no partial geometry");
    renderer.draw(first);
    check(renderer.stats().submissions==18,"validation rejection preserves renderer usability");
    std::thread foreign([&]{rejects([&]{renderer.draw_batch(draws.data(),1);},"batch obeys owner thread");});foreign.join();
}
void batch_geometry_bound() {
    Fixture f;const auto original=f.vertices;f.vertices.clear();f.vertices.reserve(40000*32);
    for(unsigned i=0;i<10000;++i)f.vertices.insert(f.vertices.end(),original.begin(),original.end());
    auto command=f.command();command.vertex_count=40000;command.vertices={f.vertices.data(),f.vertices.size()};
    const auto captured=capture_draw(f.decoder.state(),command,f.memory);const auto first=packet(captured);
    const std::array<DrawPacket,2> draws{{first,first}};
    GlesRenderer renderer;renderer.draw_batch(draws.data(),draws.size());
    check(renderer.stats().draws==2&&renderer.stats().submissions==2,"16-bit vertex bound splits compatible groups without wrapping indices");
    check(fake::submitted_vertices.size()==40000*132 && *std::max_element(fake::submitted_indices.begin(),fake::submitted_indices.end())==39999,"large group retains its full vertex/index range");
    fake::error=GL_INVALID_OPERATION;
    rejects([&]{renderer.draw_batch(draws.data(),1);},"driver error during batch propagates");
    rejects([&]{renderer.draw_batch(nullptr,0);},"failed batch latches context");
}
void parallel_batch_preparation() {
    Fixture fixture; auto captured = fixture.capture(); const auto first = packet(captured);
    std::vector<DrawPacket> draws(256, first);
    GlesRenderer renderer;
    for (unsigned repeat = 0; repeat < 4; ++repeat) renderer.draw_batch(draws.data(), draws.size());
    check(renderer.stats().draws == 1024 && renderer.stats().submissions == 4,
          "parallel preparation keeps all packets ordered and merges the same compatible geometry");
    const auto submitted = fake::draws;
    for (unsigned index : {0u, 127u, 255u}) {
        draws[index] = {};
        rejects([&] { renderer.draw_batch(draws.data(), draws.size()); },
                "invalid packet at any position rejects parallel preparation");
        check(fake::draws == submitted, "parallel failure submits no partial geometry");
        draws[index] = first;
    }
    renderer.draw_batch(draws.data(), draws.size());
    check(renderer.stats().submissions == 5, "preparation workers remain reusable after validation failures");
}
void program_uniform_values() {
    fake::track_uniforms=true;
    fake::uniform_updates=0;fake::negative_uniform_updates=0;
    Fixture fixture;auto captured=fixture.capture();
    auto first=packet(captured);
    GlesRenderer renderer;
    renderer.draw(first);
    const auto initial=fake::uniform_updates;
    check(initial>0,"a new program uploads its initial uniform values");
    const auto original_program=fake::current_program;
    const auto transform_uploads=fake::transform_uploads;
    renderer.draw(first);
    check(fake::uniform_updates==initial,"unchanged draws retain the same driver uniform state");
    check(fake::transform_uploads==transform_uploads,"unchanged transforms retain the same buffer storage");
    auto transform=first.transform->uniforms;transform.position[0][3]+=1;
    auto moved=first;moved.transform=std::make_shared<const TransformSnapshot>(TransformSnapshot{first.transform->pipeline,transform,first.transform->state_revision});
    renderer.draw(moved);
    check(fake::transform_uploads==transform_uploads+1 && fake::uploaded_transform.position[0][3]==transform.position[0][3],"changed transform uploads its new buffer bytes");
    renderer.draw(first);
    check(fake::transform_uploads==transform_uploads+2 && fake::uploaded_transform.position==first.transform->uniforms.position,"restoring a transform restores the buffer contents");
    auto uniforms=first.tev->uniforms;uniforms.registers[1]={17,31,63,127};
    auto changed=first;changed.tev=std::make_shared<const TevMaterial>(TevMaterial{first.tev->pipeline,uniforms,first.tev->state_revision});
    renderer.draw(changed);
    auto location=fake::uniform_locations.at({original_program,"uGxTevRegisters[1]"});
    check(fake::uniform_updates==initial+1 && fake::uniform_values.at(location)==std::array<double,4>{17,31,63,127},"changing one register updates exactly that register in the driver");
    renderer.draw(first);
    check(fake::uniform_values.at(location)==std::array<double,4>{0,0,0,0},"restoring a prior packet restores its register values");
    auto other_pipeline=first.tev->pipeline;other_pipeline.alpha_compare[0]=TevCompare::less;
    auto other=first;other.tev=std::make_shared<const TevMaterial>(TevMaterial{other_pipeline,uniforms,first.tev->state_revision});
    renderer.draw(other);
    const auto other_program=fake::current_program, before=fake::uniform_updates;
    check(other_program!=original_program,"different shader keys use distinct program state");
    const auto retained_transform_uploads=fake::transform_uploads;
    renderer.draw(first);
    check(fake::transform_uploads==retained_transform_uploads,"program switches share the existing matching transform buffer");
    check(fake::current_program==original_program && fake::uniform_updates==before,"switching programs retains each program's own values");
    GlesLimits limits;limits.programs=1;GlesRenderer evicting(limits);
    evicting.draw(first);evicting.draw(other);const auto evicted=fake::current_program;
    const auto previous_updates=fake::uniform_updates;
    evicting.draw(first);
    check(fake::current_program!=evicted && fake::uniform_updates>previous_updates,"a recreated program uploads fresh values after eviction");
    check(fake::negative_uniform_updates==0,"inactive uniform locations issue no driver calls");
    fake::track_uniforms=false;
}
void program_working_set() {
    Fixture fixture;auto captured=fixture.capture();const auto first=packet(captured);
    std::vector<DrawPacket> packets;
    for(unsigned i=0;i<40;++i){
        auto pipeline=first.tev->pipeline;
        pipeline.alpha_compare={TevCompare(i%8),TevCompare(i/8)};
        auto next=first;
        next.tev=std::make_shared<const TevMaterial>(TevMaterial{pipeline,first.tev->uniforms,first.tev->state_revision});
        packets.push_back(std::move(next));
    }
    GlesLimits small;small.programs=32;GlesRenderer evicting(small),retained;
    for(unsigned pass=0;pass<3;++pass)for(const auto& p:packets){evicting.draw(p);retained.draw(p);}
    check(evicting.stats().shader_compiles==120,"a working set larger than the small cache recompiles each pass");
    check(retained.stats().shader_compiles==40,"default cache retains a multi-material working set across passes");
}
void failed_upload_poison() {
    GlesRenderer renderer;
    Fixture fixture;
    auto original = fixture.capture();
    renderer.draw(packet(original));
    std::fill(fixture.memory.bytes.begin(), fixture.memory.bytes.end(), 0x42);
    auto changed = fixture.capture();
    fake::error = GL_INVALID_ENUM;
    rejects([&] { renderer.draw(packet(changed)); }, "draw must report GL error");
    const auto uploads = fake::uploads, draws = fake::draws;
    rejects([&] { renderer.draw(packet(original)); }, "a failed renderer cannot trust its old image cache");
    rejects([&] { renderer.clear({{0, 0, 0}}); }, "clear after GL failure");
    rejects([&] { renderer.present(640, 480); }, "present after GL failure");
    rejects([&] { renderer.readback(); }, "readback after GL failure");
    check(fake::uploads == uploads && fake::draws == draws, "poisoned renderer issues no further draw/upload");
    const auto reads=fixture.memory.reads; const auto command=fixture.command();
    rejects([&]{renderer.draw(fixture.decoder.state(),command,fixture.memory);},"raw capture after GL failure rejects before source access");
    check(fixture.memory.reads==reads,"poisoned renderer does not record new packets");
    check(renderer.stats().draws == 1, "statistics remain readable after failure");
}
void inherited_transfer_state() {
    GlesRenderer renderer;
    Fixture fixture;
    auto captured = fixture.capture();
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 19);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 3);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
    GLuint buffers[2]{}, sampler = 0;
    glGenBuffers(2, buffers);
    glGenSamplers(1, &sampler);
    glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffers[0]);
    glBindSampler(3, sampler);
    renderer.draw(packet(captured));
    check(fake::unpack_seen == 0 && fake::unpack_pbo_seen == 0 && fake::sampler_seen == 0,
          "external row/PBO/sampler state cannot redirect texture upload or sampling");
    check(fake::unpack_required == captured.packet->textures[3]->levels()[0].rgba.size(), "upload fits owned bytes");
    glPixelStorei(GL_PACK_ROW_LENGTH, 700);
    glPixelStorei(GL_PACK_SKIP_ROWS, 1);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 8);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buffers[1]);
    const auto pixels = renderer.readback();
    check(fake::pack_seen == 0 && fake::pack_pbo_seen == 0 && fake::pack_required == pixels.size(),
          "readback fits owned allocation regardless of inherited pixel-store state");
    glDeleteBuffers(2, buffers);
    glDeleteSamplers(1, &sampler);
}
void fence_failure_and_thread_owner() {
    GlesRenderer renderer;
    renderer.present(640, 480);
    fake::wait_result = GL_WAIT_FAILED;
    rejects([&] { renderer.present(640, 480); }, "failed retirement is not successful presentation");
    rejects([&] { renderer.present(640, 480); }, "failed retirement cannot accumulate more fences");
    fake::wait_result = GL_ALREADY_SIGNALED;
    GlesRenderer other;
    Fixture fixture;
    auto captured = fixture.capture();
    std::thread foreign(
        [&] { rejects([&] { other.draw(packet(captured)); }, "foreign thread cannot use GL context"); });
    foreign.join();
    other.draw(packet(captured));
    check(other.stats().draws == 1, "owner remains usable after foreign-thread rejection");
}
void captured_texture_cache() {
    GlesRenderer renderer; Fixture f; const auto command=f.command();
    renderer.draw(f.decoder.state(),command,f.memory);
    auto stats=renderer.stats();
    check(stats.draws==1&&stats.capture_cache.misses==1&&stats.texture_uploads==1&&fake::draw_first==0xa5,"first raw draw captures and uploads original pixels");
    renderer.draw(f.decoder.state(),command,f.memory);
    stats=renderer.stats();
    check(stats.draws==2&&stats.capture_cache.hits==1&&stats.texture_uploads==1&&fake::draw_first==0xa5,"raw draws reuse exact decoded content and GPU texture");
    std::fill(f.memory.bytes.begin(),f.memory.bytes.end(),0x42);
    renderer.draw(f.decoder.state(),command,f.memory); stats=renderer.stats();
    check(stats.capture_cache.misses==2&&stats.texture_uploads==2&&fake::draw_first==0x42,"same-address source mutation decodes and uploads new pixels");
    f.bp(0x83,1);renderer.draw(f.decoder.state(),command,f.memory);stats=renderer.stats();
    check(stats.capture_cache.hits==2&&stats.texture_uploads==3,"decoded pixels share across distinct sampler bindings");
    f.bp(0x83,0);std::fill(f.memory.bytes.begin(),f.memory.bytes.end(),0xa5);
    renderer.draw(f.decoder.state(),command,f.memory);stats=renderer.stats();
    check(stats.capture_cache.hits==3&&stats.texture_uploads==3&&fake::draw_first==0xa5,"restored original content reuses its own immutable image");
    const auto reads=f.memory.reads, draws=fake::draws;
    std::thread foreign([&]{rejects([&]{renderer.draw(f.decoder.state(),command,f.memory);},"raw draw owner check");});foreign.join();
    check(f.memory.reads==reads&&fake::draws==draws,"foreign raw draws neither read source nor touch driver");
    f.memory.fail=true;rejects([&]{renderer.draw(f.decoder.state(),command,f.memory);},"cache hits cannot bypass current source bounds");
    check(fake::draws==draws,"failed capture issues no GL draw");
    f.memory.fail=false;renderer.draw(f.decoder.state(),command,f.memory);
    GlesLimits limits;limits.texture_bytes=128;limits.textures=1;GlesRenderer bounded(limits);
    bounded.draw(f.decoder.state(),command,f.memory);bounded.draw(f.decoder.state(),command,f.memory);
    check(bounded.stats().capture_cache.bytes<=128&&bounded.stats().capture_cache.entries<=1,"decoded cache obeys renderer budget even when a cache entry cannot fit");
}
void complete_mip_cache_budget() {
    Fixture f; f.memory.bytes.resize(96,0xa5); f.bp(0x83,0x1e1d5); f.bp(0x87,0x2000);
    const auto first=f.capture();
    GlesRenderer renderer;renderer.draw(packet(first));
    check(renderer.stats().texture_bytes==168,"all decoded mip levels count toward GPU budget");
    f.memory.bytes[32]=42;const auto second=f.capture();renderer.draw(packet(second));
    check(renderer.stats().texture_uploads==2 && renderer.stats().texture_bytes==336,
          "identical base level cannot alias different lower mip content");
    renderer.draw(packet(first));check(renderer.stats().texture_uploads==2,"original complete chain stays resident");
    GlesLimits limits;limits.texture_bytes=167;GlesRenderer bounded(limits);
    const auto uploads=fake::uploads;
    rejects([&]{bounded.draw(packet(first));},"entire active chain must fit before uploading");
    check(fake::uploads==uploads,"budget failure uploads no partial mip chain");
}
void resident_texture_cache() {
    GlesRenderer renderer;Fixture f;auto first=f.capture();renderer.draw(packet(first));
    std::fill(f.memory.bytes.begin(),f.memory.bytes.end(),0x42);auto second=f.capture();renderer.draw(packet(second));
    renderer.draw(packet(first));renderer.draw(packet(second));
    check(renderer.stats().texture_uploads==2,"alternating content stays resident");
    f.bp(0x83,1);auto repeat=f.capture();renderer.draw(packet(repeat));
    check(renderer.stats().texture_uploads==3,"sampler state is part of resident texture identity");
    renderer.draw(packet(second));check(renderer.stats().texture_uploads==3,"sampler variant does not overwrite earlier object");
    GlesLimits limits;limits.textures=1;limits.texture_bytes=128;
    GlesRenderer bounded(limits);bounded.draw(packet(first));bounded.draw(packet(second));bounded.draw(packet(first));
    check(bounded.stats().texture_uploads==3 && bounded.stats().texture_bytes==128,"resident eviction obeys entry and byte budgets");
}
void warm_shader_validation() {
    GlesRenderer renderer;
    Fixture f; f.xf(0x1041, (6u << 7) | 2);
    const auto first = f.capture(); renderer.draw(packet(first)); renderer.draw(packet(first));
    check(renderer.stats().shader_compiles == 1 && renderer.stats().draws == 2, "warm program cache reuses compiled shader");
    f.f(62u * 4 + 2, 0);
    const auto invalid = f.capture();
    rejects([&] { renderer.draw(packet(invalid)); }, "warm shader still validates zero projected Q in current uniforms");
    check(renderer.stats().draws == 2 && renderer.stats().shader_compiles == 1, "invalid warm draw never reaches driver");
    f.f(62u * 4 + 2, 1);
    const auto restored = f.capture(); renderer.draw(packet(restored));
    check(renderer.stats().draws == 3 && renderer.stats().shader_compiles == 1, "valid uniform change retains program after rejected draw");
}
void rgb8_replacement_boundary() {
    GlesRenderer renderer; EfbClear clear;clear.rectangle={0,0,640,456};clear.rgba6=true;
    clear.color_write=true;clear.alpha_write=true;renderer.clear_efb(clear);
    Fixture f;auto partial=f.capture();
    renderer.draw(packet(partial));
    f.full_opaque_quad();auto full=f.capture();renderer.draw(packet(full));
    renderer.draw(packet(partial));
    check(renderer.stats().draws==3, "partial and full draws can switch EFB format");
}
void clear_boundary() {
    GlesRenderer renderer; EfbClear clear; clear.rectangle={0,0,640,456};
    const auto count=fake::clears, scissored=fake::scissored_clears;renderer.clear_efb(clear);
    check(fake::clears==count,"a constant clear waits for the next GL work");
    renderer.present(640,480);
    check(fake::clears==count+1,"native clear reaches GPU even when only depth is written");
    check(fake::scissored_clears==scissored,"a clear of the whole EFB runs without a scissor test");
    clear.rectangle={0,0,608,456};renderer.clear_efb(clear);renderer.present(640,480);
    check(fake::scissored_clears==scissored+1,"a partial clear keeps its scissor");
    clear.rectangle={639,455,2,1};rejects([&]{renderer.clear_efb(clear);},"invalid clear extent rejected");
    clear.rectangle={0,0,640,456};renderer.clear_efb(clear);
    clear.rgba6=true;clear.alpha_write=true;clear.color_write=true;renderer.clear_efb(clear);
    clear.rectangle={1,1,2,2};clear.rgba6=false;
    renderer.clear_efb(clear);
    clear.rectangle={0,0,640,456};renderer.clear_efb(clear);
    fake::error=GL_INVALID_OPERATION;
    rejects([&]{renderer.clear_efb(clear);renderer.present(640,480);},"clear propagates driver failure");
    rejects([&]{renderer.present(640,480);},"failed clear poisons renderer");
}
// A clear of alpha or colour alone is drawn: Mali's glClear reaches the masked channels too.
void masked_clears() {
    GlesRenderer renderer; EfbClear clear; clear.rectangle={0,0,640,456}; clear.rgba6=true;
    clear.color_write=true; clear.alpha_write=true; clear.depth_write=false; renderer.clear_efb(clear); renderer.present(640,480);
    // The clears and draws of a present, with a clear waiting or without.
    const auto present=[&](const EfbClear* waiting) {
        const auto clears=fake::clears, draws=fake::draws;
        if (waiting) renderer.clear_efb(*waiting);
        renderer.present(640,480);
        return std::pair<unsigned, unsigned>{fake::clears-clears, fake::draws-draws};
    };
    const auto idle=present(nullptr);
    const std::pair<unsigned, unsigned> drawn{idle.first, idle.second+1}, cleared{idle.first+1, idle.second};
    clear.rectangle={0,52,640,352};
    check(present(&clear)==cleared,"a clear of every channel uses glClear");
    clear.color_write=false; check(present(&clear)==drawn,"an alpha clear is drawn");
    clear.color_write=true; clear.alpha_write=false; check(present(&clear)==drawn,"so is a colour clear that keeps alpha");
    clear.rgba6=false; clear.rectangle={0,0,640,456}; renderer.clear_efb(clear); renderer.present(640,480);
    check(present(&clear)==cleared,"an RGB8 clear uses glClear: its alpha stays opaque");
}
// A constant clear starts the pass that next uses its attachments, so it never costs a pass of its own:
// the EFB's waits across an offscreen pass, and the pair's, still waiting when the pass ends, is dropped.
void waiting_clears() {
    GlesRenderer renderer; Fixture f;
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    EfbClear clear; clear.rectangle={0,0,640,456}; clear.color_write=true; clear.depth_write=true;
    const auto before=fake::clears;
    renderer.clear_efb(clear);
    renderer.begin_offscreen();
    EfbClear part=clear; part.rectangle={0,64,384,384}; renderer.clear_efb(part);
    renderer.end_offscreen(); renderer.wait_until_idle();
    check(fake::clears==before+1,"only the offscreen pass's own whole clear reaches GL inside it");
    const auto draws=fake::draws;
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    check(fake::clears==before+2 && fake::draws==draws+1,"the EFB's clear runs before the next draw into it");
}
// A renderer serves one EFB layout; work planned for another frame height is refused.
void efb_layout_boundary() {
    GlesLimits limits; limits.efb = EfbLayout{480};
    GlesRenderer renderer(limits); EfbClear clear; clear.efb = EfbLayout{480}; clear.rectangle={0,0,640,480};
    const auto count=fake::clears;renderer.clear_efb(clear);renderer.present(640,480);
    check(fake::clears==count+1,"a 640x480 frame clears whole");
    clear.rectangle={0,0,640,481};rejects([&]{renderer.clear_efb(clear);},"clears stay inside the 480-row frame");
    clear.efb = EfbLayout{}; clear.rectangle={0,0,640,456};
    rejects([&]{renderer.clear_efb(clear);},"a clear planned for a 456-row frame is refused");
}
void display_copy_boundary() {
    GlesRenderer renderer;DisplayCopy copy;copy.width=16;copy.height=16;copy.stride=64;
    copy.filter={{0,64,0}};copy.clamp_top=true;copy.clamp_bottom=true;
    alignas(32)std::array<std::uint8_t,1024> bytes{};
    glPixelStorei(GL_PACK_SKIP_ROWS,5);glPixelStorei(GL_PACK_SKIP_PIXELS,9);glBindBuffer(GL_PIXEL_PACK_BUFFER,123);
    renderer.copy_display(copy,bytes.data(),bytes.size());
    check(fake::pack_seen==0&&fake::pack_pbo_seen==0&&fake::pack_required==15*64+32,"XFB GPU readback obeys explicit row stride and bounds");
    auto calls=fake::draws;rejects([&]{renderer.copy_display(copy,bytes.data(),16);},"short XFB target rejected");
    check(fake::draws==calls,"short copy target fails before GL draw");
    FramebufferView frame{{bytes.data(),bytes.size()},16,16,64};
    glPixelStorei(GL_UNPACK_SKIP_ROWS,7);glPixelStorei(GL_UNPACK_SKIP_PIXELS,3);glBindBuffer(GL_PIXEL_UNPACK_BUFFER,456);glBindSampler(0,789);
    renderer.present_framebuffer(frame,640,480);
    check(fake::unpack_seen==0&&fake::unpack_pbo_seen==0&&fake::unpack_required==15*64+32,"VI upload honors actual XFB stride and resets inherited transfers");
    renderer.present_framebuffer({},640,480,true);
    check(renderer.stats().display_copies==1&&renderer.stats().presentations==2,"copy and VI counters separate");
    fake::error=GL_INVALID_OPERATION;rejects([&]{renderer.copy_display(copy,bytes.data(),bytes.size());},"copy driver error propagates");
    rejects([&]{renderer.present_framebuffer(frame,640,480);},"failed copy cannot present");
}
void repeated_presentation() {
    GlesRenderer renderer; Fixture f;
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    DisplayCopy copy;copy.width=16;copy.height=16;copy.stride=64;
    copy.filter={{0,64,0}};copy.clamp_top=true;copy.clamp_bottom=true;
    alignas(32)std::array<std::uint8_t,1024> bytes{};
    FramebufferView frame{{bytes.data(),bytes.size()},16,16,64};
    renderer.copy_display(copy,bytes.data(),bytes.size());
    check(renderer.present_framebuffer(frame,640,480) && !renderer.present_framebuffer(frame,640,480) &&
          renderer.stats().presentations==1,"direct path does not present an unchanged XFB again");
    check(renderer.present_framebuffer(frame,320,240),"a new drawable extent presents");
    alignas(32)std::array<std::uint8_t,1024> next{};
    renderer.copy_display(copy,next.data(),next.size());
    check(!renderer.present_framebuffer(frame,320,240),"a copy into another XFB leaves the shown one unchanged");
    renderer.copy_display(copy,bytes.data(),bytes.size());
    check(renderer.present_framebuffer(frame,320,240),"a display copy into the shown XFB presents again");
    check(renderer.present_framebuffer({},320,240,true) && !renderer.present_framebuffer({},320,240,true) &&
          renderer.present_framebuffer(frame,320,240),"black state is part of the presented image");
    GlesRenderer packet;
    packet.copy_display(copy,bytes.data(),bytes.size());
    check(packet.present_framebuffer(frame,640,480) && packet.present_framebuffer(frame,640,480),
          "without the direct path every retrace presents");
}
void depth_query_transfer_bounds() {
    GlesRenderer renderer;
    auto calls=fake::draws;
    rejects([&]{renderer.peek_depth(-1,0);},"negative depth query rejected");
    rejects([&]{renderer.peek_depth(640,455);},"wide depth query rejected");
    rejects([&]{renderer.peek_depth(639,528);},"depth query below the EFB's 528 rows rejected");
    rejects([&]{renderer.peek_color(0,528);},"colour query below the EFB's 528 rows rejected");
    check(fake::draws==calls,"invalid depth query performs no GL draw");
    glPixelStorei(GL_PACK_SKIP_ROWS,5);glPixelStorei(GL_PACK_SKIP_PIXELS,9);glBindBuffer(GL_PIXEL_PACK_BUFFER,123);
    renderer.peek_depth(639,455);
    check(fake::pack_seen==0&&fake::pack_pbo_seen==0&&fake::pack_required==640u*456u*4u,"depth read resets pack state for the EFB's RGBA depth");
    GlesRenderer failing;
    fake::error=GL_INVALID_OPERATION;rejects([&]{failing.peek_depth(0,0);},"driver depth failure reported");
    rejects([&]{failing.peek_depth(0,0);},"failed depth renderer remains poisoned");
}
// Rows below a 456-row frame are the strip's: peeks there read the strip target, depth peeks
// sharing one readback of its rows until the next EFB write.
void strip_row_peeks() {
    GlesRenderer renderer; Fixture f; const auto command=f.command();
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    auto reads=fake::read_pixels;
    renderer.peek_depth(0,456); renderer.peek_depth(639,527);
    check(fake::read_pixels==reads+1 && fake::pack_required==640u*72u*4u,"strip depth peeks read the strip's rows once");
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    renderer.peek_depth(5,500);
    check(fake::read_pixels==reads+2,"an EFB write makes the next strip peek read again");
    renderer.peek_color(5,500);
    check(fake::read_pixels==reads+3 && fake::pack_required==4u,"a strip colour peek reads one pixel");
    reads=fake::read_pixels;
    renderer.peek_depth(10,10);
    check(fake::read_pixels==reads+1 && fake::pack_required==640u*456u*4u,"frame peeks still read the frame's rows");
}
// A constant clear across the frame's last row waits in two parts: the frame's for the next GL
// work, the strip's for the strip's next use.
void split_clear_waits_per_target() {
    GlesRenderer renderer; EfbClear clear; clear.rectangle={0,0,32,24}; clear.strip_rectangle={0,40,32,8};
    clear.color_write=true; clear.depth_write=false;
    const auto count=fake::clears; renderer.clear_efb(clear);
    check(fake::clears==count,"a split constant clear waits");
    renderer.present(640,480);
    check(fake::clears==count+1,"the next GL work runs only the frame's part");
    renderer.peek_color(5,500);
    check(fake::clears==count+2,"a strip peek runs the strip's part first");
    renderer.peek_color(5,500);
    check(fake::clears==count+2,"the strip's part runs once");
}
// Live depth peeks with no EFB write between them share one readback of the whole EFB's depth;
// an EFB write in between makes the next peek read it again.
void live_depth_peeks_share_a_readback() {
    GlesRenderer renderer; Fixture f; const auto command=f.command();
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    auto reads=fake::read_pixels;
    renderer.peek_depth(10,10); renderer.peek_depth(20,30); renderer.peek_depth(600,400);
    check(fake::read_pixels==reads+1 && fake::pack_required==640u*456u*4u && renderer.stats().live_peeks==3,
          "three peeks with no EFB write between them read the EFB's depth once");
    reads=fake::read_pixels;
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    renderer.peek_depth(10,10); renderer.peek_depth(11,10);
    check(fake::read_pixels==reads+1,"an EFB write between peeks makes the next one read again");
    reads=fake::read_pixels;
    EfbClear clear; clear.rectangle={0,0,640,456}; clear.color_write=true; clear.depth_write=true;
    renderer.clear_efb(clear);
    renderer.peek_depth(10,10);
    check(fake::read_pixels==reads+1,"an EFB clear counts as a write");
}
// An asynchronous depth readback: requests with no EFB write between them share one readback of
// the whole EFB, values arrive after the wait, a write in between takes another, and a released
// handle's slot is reused.
void asynchronous_depth_readback() {
    GlesRenderer renderer; Fixture f; const auto command=f.command();
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    auto reads=fake::read_pixels;
    const int a=renderer.request_depth_readback(), b=renderer.request_depth_readback();
    std::uint32_t value=0;
    check(a>=0 && a==b && fake::read_pixels==reads+1 && fake::pack_required==640u*456u*4u,
          "requests with no EFB write between them share one whole-EFB readback");
    renderer.wait_depth_readback(a);
    check(renderer.depth_readback_value(a,10,10,value) && !renderer.depth_readback_value(a,640,0,value),
          "an arrived readback answers inside the EFB only");
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    const int c=renderer.request_depth_readback();
    check(c>=0 && c!=a && fake::read_pixels==reads+2,"an EFB write between requests takes another readback");
    check(!renderer.depth_readback_value(c,10,10,value),"a readback not waited for answers nothing yet");
    renderer.release_depth_readback(a); renderer.release_depth_readback(b); renderer.release_depth_readback(c);
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    check(renderer.request_depth_readback()==a,"a released readback's slot is reused");
}
void validation_precedes_mutation() {
    GlesRenderer renderer;
    DrawPacket incomplete;
    rejects([&] { renderer.draw(incomplete); }, "incomplete packet rejected");
    Fixture fixture;
    auto captured = fixture.capture();
    renderer.draw(packet(captured));
    check(renderer.stats().draws == 1, "pure validation failure does not corrupt renderer state");
    rejects([&] { renderer.present(0, 480); }, "invalid drawable rejected");
    renderer.present(640, 480);
}
} // namespace
void explicit_completion() {
    GlesRenderer renderer;
    renderer.wait_until_idle();
    fake::wait_result = GL_CONDITION_SATISFIED;
    renderer.wait_until_idle();
    fake::wait_result = GL_TIMEOUT_EXPIRED;
    rejects([&] { renderer.wait_until_idle(); }, "timed out GPU completion rejects");
    rejects([&] { renderer.clear({{0,0,0}}); }, "failed completion latches renderer failure");
    fake::wait_result = GL_ALREADY_SIGNALED;
}
// A driver that builds uncached programs while it submits their draws can take seconds to retire a
// frame; the renderer waits instead of failing.
void slow_retirement_is_a_hitch() {
    GlesRenderer renderer;
    for (int frame = 0; frame < 4; ++frame) renderer.present(640, 480);
    fake::timeouts_before_signal = 3;
    renderer.present(640, 480);
    check(fake::timeouts_before_signal == 0, "a frame that retires after three seconds is waited for");
    renderer.present(640, 480);
    fake::timeouts_before_signal = 5;
    renderer.wait_until_idle();
    check(fake::timeouts_before_signal == 0, "GPU work that retires late completes");
    renderer.present(640, 480);
}
void program_reuse_across_tev_colours() {
    GlesLimits limits; limits.direct.shading=DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command=f.command();
    const auto misses=[&]{renderer.draw_direct(f.decoder.state(),command,f.memory);renderer.wait_until_idle();return renderer.stats().direct.program_misses;};
    const auto first=misses();
    f.bp(0xe2,0x010020);
    check(misses()==first,"in-range TEV colour writes keep the program");
    f.bp(0xe2,0x0107ff);
    const auto wide=misses();
    check(wide>first,"an out-of-range TEV register selects the wrapping program");
    f.bp(0xe2,0x010020);
    check(misses()==wide,"back in range reuses the first program");
}
// GX blends colour with the TEV alpha and stores the constant alpha; a destination factor that
// reads the TEV alpha needs an alpha-only pass for the constant.
void constant_alpha_with_source_alpha_blend() {
    GlesLimits limits; limits.direct.shading=DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f;
    fake::track_uniforms=true;
    f.bp(0x43,1); f.bp(0x40,0x17); f.bp(0x41,0xf4b9); f.bp(0x42,0x1c0);
    const auto draws=fake::draws, alpha_only=fake::alpha_only_draws;
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    check(fake::draws==draws+2 && fake::alpha_only_draws==alpha_only+1,"a non-zero constant is stored by an alpha-only second draw");
    check(fake::alpha_only_depth_func==GL_EQUAL && !fake::alpha_only_depth_mask && !fake::alpha_only_blend,
          "the alpha pass writes, unblended, where the draw left its depth");
    check(std::fabs(fake::alpha_only_constant[0]-0xc0/255.0)<1e-6 && fake::alpha_only_constant[1]==0,
          "the alpha pass outputs the constant");
    check(fake::color_mask==std::array<GLboolean,4>{{GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE}} && fake::depth_mask &&
          fake::depth_func==GL_LEQUAL && fake::enabled.count(GL_BLEND),"the draw's own state returns after the alpha pass");
    f.bp(0x42,0x100);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    check(fake::draws==draws+3 && fake::alpha_only_draws==alpha_only+1,"a zero constant needs no alpha pass");
    fake::track_uniforms=false;
}
void program_follows_lod_bias() {
    GlesLimits limits; limits.direct.shading=DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command=f.command();
    const auto misses=[&]{renderer.draw_direct(f.decoder.state(),command,f.memory);renderer.wait_until_idle();return renderer.stats().direct.program_misses;};
    const auto first=misses();
    f.bp(0x83,0x210);
    const auto biased=misses();
    check(biased>first,"a LOD bias selects the program that samples with it");
    f.bp(0x83,0x410);
    check(misses()==biased,"another bias keeps that program");
    f.bp(0x83,0);
    check(misses()==biased,"a zero bias returns to the first program");
}
// Unready programs: a draw waits for the builder only up to unready_link_ms, and request
// workers take the oldest or the newest request.
void unready_program_policy() {
    using std::chrono::milliseconds;
    check(!link_unready_program(false, milliseconds(1000), 50), "a program is requested before the GL thread links it");
    check(!link_unready_program(true, milliseconds(49), 50), "draws wait while the builder has time left");
    check(link_unready_program(true, milliseconds(50), 50), "after unready_link_ms the GL thread links the program");
    check(!link_unready_program(true, milliseconds(100000), 0), "unready_link_ms 0 always waits for the builder");
    check(!link_unready_program(true, milliseconds(80), 50, milliseconds(100), 250) &&
          link_unready_program(true, milliseconds(80), 50, milliseconds(250), 250),
          "the GL thread links again only unready_link_interval_ms after its last link");
    std::deque<int> queue{1, 2, 3};
    check(take_request(queue, false) == 1 && take_request(queue, true) == 3 && queue.size() == 1 && queue.front() == 2,
          "requests are taken oldest or newest first");
    ProgramRequests requests;
    ProgramRequests::Request taken;
    check(requests.add(1, "v1", "f1") && requests.add(2, "v2", "f2") && !requests.add(1, "v1", "f1"),
          "a program is requested once while pending");
    check(requests.take(taken, false) && taken.key == 1 && taken.vertex == "v1" && requests.pending(1),
          "a taken request stays pending while a worker builds it");
    check(!requests.claim(1) && requests.pending(1), "the GL thread does not take back a request a worker builds");
    check(requests.claim(2) && !requests.pending(2) && !requests.queued() && !requests.take(taken, false),
          "the GL thread takes back a queued request, so no worker builds it again");
    check(requests.queued_count() == 0 && requests.pending_count() == 1, "queued requests are always pending: one in flight, none queued");
    requests.done(1);
    check(!requests.pending(1) && !requests.claim(1) && requests.add(1, "v1", "f1"), "a finished request can be made again");
    GlesRenderer renderer; Fixture f;
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    const auto stats = renderer.stats().direct;
    check(stats.fallback_links == 0 && stats.program_waits[0] + stats.program_waits[4] == 0,
          "programs linked without a builder never waited");
}
void rejected_program_skips_draws() {
    GlesRenderer renderer; Fixture f; const auto command=f.command();
    fake::links=GL_FALSE;
    const auto before=fake::draws;
    renderer.draw_direct(f.decoder.state(),command,f.memory); renderer.wait_until_idle();
    check(fake::draws==before && renderer.stats().direct.unready_draws==1,"a program the driver rejects skips its draws");
    fake::links=GL_TRUE;
    renderer.draw_direct(f.decoder.state(),command,f.memory); renderer.wait_until_idle();
    check(fake::draws==before && renderer.stats().direct.unready_draws==2,"the rejected program is not linked again");
    f.bp(0xc1,0x08fff0);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    check(fake::draws==before+1,"other programs still draw after a rejection");
}
// A reader that names texture sources with a write generation (MemoryReader::source_identity).
struct GenerationMemory : test::Memory {
    std::uint64_t generation = 1;
    ByteView view(std::uint32_t address, std::size_t size) override {
        if (address != 0x8000 || size > bytes.size()) return {};
        return {bytes.data(), size};
    }
    SourceIdentity source_identity(const void* data, std::size_t) override { return {data, generation}; }
};
void texture_generations() {
    GlesRenderer renderer; Fixture f; const auto command = f.command();
    GenerationMemory memory; memory.bytes = f.memory.bytes;
    renderer.draw_direct(f.decoder.state(), command, memory); renderer.wait_until_idle();
    const auto validations = renderer.stats().direct.texture_validations;
    for (int frame = 0; frame < 32; ++frame) {
        renderer.present(640, 480);
        renderer.draw_direct(f.decoder.state(), command, memory); renderer.wait_until_idle();
    }
    auto s = renderer.stats().direct;
    check(s.texture_validations - validations == 2, "an unchanged source generation skips all but one in sixteen source hashes");
    const auto mutations = s.texture_mutations;
    std::fill(memory.bytes.begin(), memory.bytes.end(), 0x42); ++memory.generation;
    renderer.present(640, 480);
    renderer.draw_direct(f.decoder.state(), command, memory); renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.texture_mutations == mutations + 1 && fake::draw_first == 0x42, "a new source generation hashes the source and sees the change");
}
// Resident Evil 4's village alternates between views that use about 390 small textures.
void large_texture_working_set() {
    struct Textures : test::Memory {
        std::vector<std::uint8_t> texels = std::vector<std::uint8_t>(0x20000);
        ByteView view(std::uint32_t address, std::size_t size) override {
            if (address < 0x8000 || address - 0x8000 + size > texels.size()) return {};
            return {texels.data() + (address - 0x8000), size};
        }
    };
    const unsigned count = 400;
    const auto uploads = [&](const GlesLimits& limits) {
        GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
        Textures memory;
        for (unsigned frame = 0; frame < 3; ++frame) {
            for (unsigned i = 0; i < count; ++i) {
                f.bp(0x97, (0x8000 + i * 0x100) >> 5);
                renderer.draw_direct(f.decoder.state(), command, memory);
            }
            renderer.wait_until_idle(); renderer.present(640, 480);
        }
        check(!renderer.failed(), "texture working set draws");
        return renderer.stats().direct.texture_uploads;
    };
    check(uploads({}) == count, "a frame's textures stay cached while they fit the byte budget");
    GlesLimits small; small.direct.texture_bytes = 4096;
    check(uploads(small) == count, "textures drawn every frame stay cached past the byte budget");
    small.direct.texture_bytes_in_use = 4096;
    check(uploads(small) > count, "the budget for textures in use still evicts");
}
void direct_draw_path() {
    GlesRenderer renderer; Fixture f; const auto command=f.command();
    const auto before=fake::draws;
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    check(fake::draws==before,"direct draws defer GL submission");
    renderer.wait_until_idle();
    auto s=renderer.stats().direct;
    check(fake::draws==before+1 && fake::element_bytes==12*4 && fake::draw_first==0xa5,
          "identical adjacent direct draws merge into one submission of both quads");
    check(s.draws==2 && s.submissions==1 && s.segments==1 && s.texture_uploads==1 && s.program_misses==1 &&
          s.uniform_blocks==1 && s.state_plans==1,"direct path plans program, state, uniforms and texture once");
    std::fill(f.memory.bytes.begin(),f.memory.bytes.end(),0x42);
    renderer.draw_direct(f.decoder.state(),command,f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.texture_uploads==1 && s.texture_validations==0,"sources are validated once per frame");
    renderer.present(640,480);
    renderer.draw_direct(f.decoder.state(),command,f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.texture_uploads==2 && s.texture_mutations==1 && fake::draw_first==0x42,"next frame detects same-address source mutation");
    f.f(0,2.0f);
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    f.f(0,1.0f);
    renderer.draw_direct(f.decoder.state(),command,f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.uniform_blocks==5 && s.submissions==5 && s.program_misses==1,"matrix changes are uniform blocks, not programs");
    f.bp(0xf3,0x3f0011);
    renderer.draw_direct(f.decoder.state(),command,f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.program_misses==1 && s.state_plans==5,"alpha reference is per-draw state");
    // Texture registers written again with the same values keep the plan and resolved textures.
    renderer.draw_direct(f.decoder.state(),command,f.memory);
    const auto lookups=renderer.stats().direct.texture_lookups, plans=renderer.stats().direct.state_plans;
    f.bp(0x97,f.decoder.state().bp(0x97)); renderer.draw_direct(f.decoder.state(),command,f.memory);
    f.bp(0x97,f.decoder.state().bp(0x97)); renderer.draw_direct(f.decoder.state(),command,f.memory);
    s=renderer.stats().direct;
    check(s.texture_lookups==lookups && s.state_plans==plans,"identical register writes reuse the plan and resolved textures");
    f.bp(0x88,f.decoder.state().bp(0x88)^1); renderer.draw_direct(f.decoder.state(),command,f.memory);
    s=renderer.stats().direct;
    check(s.texture_lookups==lookups+1 && s.state_plans==plans+1,"a changed register plans and resolves again");
    // BP 0xe0-0xe7 hold the last colour or konst write: a colour change followed by an unchanged
    // konst write leaves the BP value equal, as nw4r layout materials write them.
    f.bp(0xe2,0x0ff0ff); f.bp(0xe2,(1u<<23)|0x10); renderer.draw_direct(f.decoder.state(),command,f.memory);
    const auto tev_plans=renderer.stats().direct.state_plans;
    f.bp(0xe2,0x000000); f.bp(0xe2,(1u<<23)|0x10); renderer.draw_direct(f.decoder.state(),command,f.memory);
    check(renderer.stats().direct.state_plans==tev_plans+1,"a TEV colour change behind an equal konst write plans again");
    f.bp(0xe2,0x000000); f.bp(0xe2,(1u<<23)|0x20); f.bp(0xe2,(1u<<23)|0x10); renderer.draw_direct(f.decoder.state(),command,f.memory);
    check(renderer.stats().direct.state_plans==tev_plans+1,"equal TEV colour and konst registers keep the plan");
    renderer.wait_until_idle();
    f.bp(0x43,2);
    const auto draws=fake::draws;
    rejects([&]{renderer.draw_direct(f.decoder.state(),command,f.memory);},"unsupported pixel format rejected before submission");
    check(fake::draws==draws && !renderer.failed(),"rejected direct draw issues no GL draw and leaves the renderer usable");
    f.bp(0x43,0);
    GlesLimits limits; limits.direct.verify_textures=true; GlesRenderer verified(limits); Fixture g; const auto other=g.command();
    verified.draw_direct(g.decoder.state(),other,g.memory);
    std::fill(g.memory.bytes.begin(),g.memory.bytes.end(),0x17);
    verified.draw_direct(g.decoder.state(),other,g.memory); verified.wait_until_idle();
    check(verified.stats().direct.texture_mutations==1 && verified.stats().direct.submissions==2 && fake::draw_first==0x17,
          "verification hashes every use and splits submissions on new content");
}
// The RGB XFB presentation shader's mapping (renderer.cpp) against a nearest blit's, rows
// flipped: destination pixel centres mapped to source coordinates, floored, over the extents ports use.
void present_mapping() {
    for (const auto& [source, destination] : std::vector<std::pair<int, int>>{{448, 480}, {456, 480}, {480, 480}, {640, 640},
                                                                            {640, 720}, {456, 720}, {608, 640}, {448, 1080}}) {
        for (int p = 0; p < destination; ++p) {
            const int flipped = destination - 1 - p;
            const int shader = (flipped * 2 + 1) * source / (destination * 2);
            // Blit: destination rows from destination down to 0 take source rows 0 up to source.
            const double blit = (double(destination) - (p + 0.5)) * source / destination;
            check(shader == int(std::floor(blit)), "presentation samples the texel a nearest blit samples");
            // The shader's division-free quotient: a float estimate corrected by products.
            const int n = (flipped * 2 + 1) * source, d = destination * 2;
            int q = int(float(n) / float(d));
            q += int((q + 1) * d <= n) - int(q * d > n);
            check(q == shader, "presentation's corrected float quotient is the integer quotient");
        }
    }
}
void no_blits_on_the_frame_path() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; f.memory.bytes.resize(64, 0xa5);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    const auto blits = fake::blits, draws = fake::draws;
    TextureCopy p; p.width = 16; p.height = 8; p.format = 4; p.half_scale = true; p.stride = 64;
    alignas(32) std::array<std::uint8_t, 256> bytes{};
    renderer.copy_texture_resident(p, bytes.data(), bytes.size(), 0x8000);
    renderer.wait_until_idle();
    check(fake::blits == blits && fake::draws > draws, "half-scale copies box-filter in the copy shader, not a blit");
    DisplayCopy copy; copy.width = 16; copy.height = 16; copy.stride = 64; copy.filter = {{0, 64, 0}};
    alignas(32) std::array<std::uint8_t, 1024> xfb{};
    renderer.copy_display(copy, xfb.data(), xfb.size());
    renderer.present_framebuffer({{xfb.data(), xfb.size()}, 16, 16, 64}, 640, 480);
    check(fake::blits == blits && renderer.stats().presentations == 1, "resident RGB XFBs present with a draw");
    check(std::none_of(fake::shader_sources.begin(), fake::shader_sources.end(),
                       [](const std::string& s) { return s.find("/(uDestination") != std::string::npos; }),
          "presentation divides no integers per pixel");
    check(std::any_of(fake::shader_sources.begin(), fake::shader_sources.end(),
                      [](const std::string& s) { return s.find("texture(uImage,vSource)") != std::string::npos; }),
          "resident RGB XFBs present with one nearest lookup per pixel");
}
void resident_copies() {
    GlesRenderer renderer; Fixture f; f.memory.bytes.resize(64,0xa5);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    TextureCopy p; p.width=8; p.height=4; p.format=1; p.luminance=true; p.stride=32;
    alignas(32) std::array<std::uint8_t,64> bytes{};
    const auto reads=fake::read_pixels;
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    check(fake::read_pixels==reads && bytes==std::array<std::uint8_t,64>{},"resident copy neither reads back nor writes memory");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    auto s=renderer.stats().direct;
    check(s.resident_copies==1 && s.resident_hits==1 && s.materialized==0,"matching I8 lookup samples the resident copy");
    f.bp(0x8b,0x400c07);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.materialized==1 && fake::read_pixels==reads+1,"incompatible sample format materializes the copy once");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    check(renderer.stats().direct.materialized==1,"materialized copy is ordinary memory afterwards");
    f.bp(0x8b,0x100c07);
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    renderer.release_resident(0x8000,32);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_hits==1 && s.materialized==1,"released copies are neither sampled nor materialized");
    GlesRenderer packet; const auto before=fake::read_pixels;
    packet.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    check(fake::read_pixels==before+1,"without the direct path copies keep CPU memory semantics");
    std::vector<std::uint8_t> identical(f.vertices.size());
    for(std::size_t i=0;i<identical.size();++i) identical[i]=f.vertices[i%32];
    auto flat=f.command(); flat.vertices={identical.data(),identical.size()};
    const auto zero=renderer.stats().direct.zero_area;
    renderer.draw_direct(f.decoder.state(),flat,f.memory);
    check(renderer.stats().direct.zero_area==zero+1,"byte-identical vertices are zero-area draws");
}
// A lookup of the copy's top rows with its stride: texel (x, y) is the copy's texel (x, y).
void resident_copy_crops() {
    GlesRenderer renderer; Fixture f; f.memory.bytes.resize(1024,0xa5);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    TextureCopy p; p.width=16; p.height=8; p.format=6; p.stride=256;
    alignas(32) std::array<std::uint8_t,512> bytes{};
    const auto reads=fake::read_pixels, copies=fake::texture_copies;
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    renderer.wait_until_idle();
    const auto copy_framebuffer=fake::array_framebuffer;
    const auto blits=fake::blits;
    f.bp(0x8b,15u|(3u<<10)|(6u<<20)); // RGBA8 16x4
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    auto s=renderer.stats().direct;
    check(s.resident_hits==1 && s.resident_crops==1 && s.materialized==0 && fake::read_pixels==reads &&
          bytes==std::array<std::uint8_t,512>{},"a shorter lookup of a resident copy neither materializes nor reads back");
    const auto crop=fake::color_attachments[fake::blit_destination];
    check(fake::blits==blits+1 && fake::texture_copies==copies && fake::blit_source==copy_framebuffer &&
          fake::blit_rect==std::array<GLint,4>{0,0,16,4} && fake::draw_texture==crop && crop!=fake::color_attachments[copy_framebuffer],
          "the lookup samples a GPU blit of the copy's rows 0-3, queued rather than copied by the driver");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_hits==2 && s.resident_crops==1 && fake::blits==blits+1,"the crop is reused while the copy stands");
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_crops==2 && fake::blits>=blits+2 && fake::texture_copies==copies && s.materialized==0,"a new copy at the address is cropped anew");
    f.bp(0x8b,7u|(3u<<10)|(6u<<20)); // RGBA8 8x4: a narrower tile row than the copy's stride
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.materialized==1 && s.resident_crops==2 && fake::read_pixels==reads+1,"a lookup with another stride still materializes");
}
// A CI lookup of a copy's index values (Twilight Princess draws its map into an offscreen target,
// copies it as R8 and samples it as C8): the palette applies on the GPU and nothing is read back.
void resident_copy_palettes() {
    GlesRenderer renderer; Fixture f; f.memory.bytes.resize(1024,0xa5);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    std::array<std::uint8_t,512> palette{};
    for(std::size_t i=0;i<palette.size();++i) palette[i]=std::uint8_t(i);
    check(bool(f.decoder.load_tlut((16u<<10)|1u,{palette.data(),palette.size()})),"TLUT load");
    TextureCopy p; p.width=16; p.height=8; p.format=8; p.stride=64;
    alignas(32) std::array<std::uint8_t,128> bytes{};
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    renderer.wait_until_idle();
    const auto copy_texture=fake::color_attachments[fake::array_framebuffer];
    const auto reads=fake::read_pixels, uploads=fake::uploads;
    f.bp(0x9b,1u|(2u<<10)); f.bp(0x8b,15u|(7u<<10)|(9u<<20)); // CI8 16x8, RGB5A3 palette at TMEM +512
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    auto s=renderer.stats().direct;
    check(s.resident_hits==1 && s.resident_palettes==1 && s.materialized==0 && fake::read_pixels==reads &&
          bytes==std::array<std::uint8_t,128>{},"a CI8 lookup of an R8 copy neither materializes nor reads back");
    const auto looked_up=fake::draw_texture;
    check(fake::uploads==uploads+1 && looked_up!=copy_texture && looked_up==fake::color_attachments[fake::array_framebuffer],
          "the lookup samples the target of a GPU pass that reads the uploaded palette");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_hits==2 && s.resident_palettes==1 && fake::uploads==uploads+1 && fake::draw_texture==looked_up,
          "the texture is reused while the copy and the palette stand");
    palette[3]^=0xff;
    check(bool(f.decoder.load_tlut((16u<<10)|1u,{palette.data(),palette.size()})),"TLUT reload");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_palettes==2 && s.materialized==0 && fake::uploads==uploads+2,"another palette is applied anew");
    TextureCopy q; q.width=16; q.height=8; q.format=0; q.luminance=true; q.stride=64;
    renderer.copy_texture_resident(q,bytes.data(),bytes.size(),0x8000);
    f.bp(0x8b,15u|(7u<<10)|(8u<<20)); // CI4 16x8 over the I4 copy
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_palettes==3 && s.materialized==0 && fake::read_pixels==reads,"a CI4 lookup of an I4 copy uses the palette pass");
    f.bp(0x8b,7u|(7u<<10)|(8u<<20)); // CI4 8x8: a narrower tile row than the copy's stride
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.materialized==1 && fake::read_pixels==reads+1,"a CI lookup with another stride still materializes");
}
// A lookup taller than the copy at its address (Sirena's 512x512 I8 over a 512x448 copy): the copy's
// rows come from the GPU copy, the rows below from memory, and nothing is read back.
void resident_copy_extension() {
    GlesRenderer renderer; Fixture f; f.memory.bytes.resize(1024,0xa5);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    TextureCopy p; p.width=16; p.height=8; p.format=8; p.stride=64;
    alignas(32) std::array<std::uint8_t,128> bytes{};
    const auto reads=fake::read_pixels, copies=fake::texture_copies, uploads=fake::uploads;
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    renderer.wait_until_idle();
    const auto copy_framebuffer=fake::array_framebuffer;
    const auto blits=fake::blits;
    f.bp(0x8b,15u|(15u<<10)|(1u<<20)); // I8 16x16
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    auto s=renderer.stats().direct;
    check(s.resident_hits==1 && s.resident_crops==1 && s.materialized==0 && fake::read_pixels==reads &&
          bytes==std::array<std::uint8_t,128>{},"a taller lookup of a resident copy neither materializes nor reads back");
    check(fake::blits==blits+1 && fake::texture_copies==copies && fake::blit_source==copy_framebuffer &&
          fake::blit_rect==std::array<GLint,4>{0,0,16,8} && fake::uploads==uploads+1 &&
          fake::draw_texture==fake::color_attachments[fake::blit_destination],
          "the lookup samples the copy's rows blitted on the GPU and uploads the memory rows below");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_hits==2 && s.resident_crops==1 && fake::blits==blits+1 && fake::uploads==uploads+1,"the texture is reused while the rows below stay as they were");
    f.memory.bytes[128]^=0xff;
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_crops==2 && s.materialized==0 && fake::uploads==uploads+2,"a change to the rows below rebuilds the texture");
}
// A downsample chain into memory holding an earlier copy: each copy replaces the start
// of the previous one, whose remaining bytes stay on the GPU until a lookup needs them.
// An I8 atlas 32x8 at 0x8000 (128-byte tile rows) and two cells whose tile rows interleave.
void strided_resident_copies() {
    Fixture f; f.memory.bytes.resize(256,0xa5);
    const auto cell=[](int width){TextureCopy p; p.width=width; p.height=8; p.format=1; p.luminance=true; p.stride=128; return p;};
    const auto lookup=[&](GlesRenderer& r,std::uint32_t image){f.bp(0x8b,image);r.draw_direct(f.decoder.state(),f.command(),f.memory);r.wait_until_idle();};
    const std::uint32_t i8_32x8=31u|(7u<<10)|(1u<<20);
    GlesLimits limits; limits.direct.stamp_resident_copies=true;
    GlesRenderer renderer(limits); lookup(renderer,i8_32x8);
    alignas(32) std::array<std::uint8_t,256> bytes{};
    renderer.copy_texture_resident(cell(16),bytes.data(),256,0x8000);
    check(std::all_of(bytes.begin()+64,bytes.begin()+128,[](auto b){return b==0;}) && std::all_of(bytes.begin()+192,bytes.end(),[](auto b){return b==0;}),
          "stamps stay inside a copy's tile rows");
    renderer.copy_texture_resident(cell(8),bytes.data()+64,192,0x8000+64);
    const auto reads=fake::read_pixels;
    lookup(renderer,i8_32x8);
    const auto s=renderer.stats().direct;
    check(s.resident_composed==1 && s.materialized==0 && fake::read_pixels==reads,"cells whose tile rows interleave leave each other intact");
}
// Cells of an I8 atlas 32x8 at 0x8000 (128-byte tile rows): copies 4 texels tall, width wide,
// whose tile rows sit stride apart.
void composed_resident_copies() {
    Fixture f; f.memory.bytes.resize(256,0xa5);
    const auto cell=[](int width,int height=4,unsigned stride=128){TextureCopy p; p.width=width; p.height=height; p.format=1; p.luminance=true; p.stride=stride; return p;};
    const auto lookup=[&](GlesRenderer& r,std::uint32_t image){f.bp(0x8b,image);r.draw_direct(f.decoder.state(),f.command(),f.memory);r.wait_until_idle();};
    const std::uint32_t i8_32x8=31u|(7u<<10)|(1u<<20);
    using Box=std::array<GLint,4>;
    {
        GlesRenderer renderer; lookup(renderer,i8_32x8);
        alignas(32) std::array<std::uint8_t,256> bytes{};
        renderer.copy_texture_resident(cell(8),bytes.data()+96,160,0x8000+96);
        renderer.copy_texture_resident(cell(16),bytes.data(),256,0x8000);
        renderer.copy_texture_resident(cell(8),bytes.data()+32,224,0x8000+32);
        const auto reads=fake::read_pixels;
        fake::array_draws.clear();
        lookup(renderer,i8_32x8);
        auto s=renderer.stats().direct;
        check(s.resident_composed==1 && s.resident_fallbacks==0 && s.materialized==0 && fake::read_pixels==reads && bytes==std::array<std::uint8_t,256>{},
              "a lookup over memory and copies partly replacing each other is composed on the GPU");
        check(fake::array_draws.size()>=4,"the composition draws memory and each copy");
        const std::vector<std::pair<GLuint,Box>> draws(fake::array_draws.end()-4,fake::array_draws.end());
        check(draws[0].second==Box{0,0,32,8} && draws[1].second==Box{24,0,8,4} && draws[2].second==Box{0,0,16,4} && draws[3].second==Box{8,0,8,4},
              "the composition draws memory, then each copy at its texels, oldest first");
        check(draws[0].first!=draws[1].first && draws[1].first!=draws[2].first && draws[2].first!=draws[3].first,"each part samples its own texture");
        const auto drawn=fake::array_draws.size();
        lookup(renderer,i8_32x8);
        s=renderer.stats().direct;
        check(s.resident_composed==2 && fake::array_draws.size()==drawn,"an unchanged composition is reused");
        renderer.copy_texture_resident(cell(8),bytes.data()+64,192,0x8000+64);
        lookup(renderer,i8_32x8);
        check(renderer.stats().direct.resident_composed==3 && fake::array_draws.size()>=drawn+5 &&
              fake::array_draws.back().second==Box{16,0,8,4},"a new copy recomposes, drawn last");
    }
    {
        GlesRenderer renderer; lookup(renderer,i8_32x8);
        alignas(32) std::array<std::uint8_t,256> bytes{};
        renderer.copy_texture_resident(cell(16),bytes.data(),256,0x8000);
        renderer.copy_texture_resident(cell(8,4,256),bytes.data()+32,224,0x8000+32);
        lookup(renderer,i8_32x8);
        const auto s=renderer.stats().direct;
        check(s.resident_composed==0 && s.resident_fallbacks==1 && s.materialized==2,"a copy laid out unlike the lookup falls back to readback");
    }
}
void resident_copy_chain() {
    Fixture f; f.memory.bytes.resize(512,0xa5);
    TextureCopy rgba; rgba.width=16; rgba.height=8; rgba.format=6; rgba.stride=256; // 512 bytes
    TextureCopy wide; wide.width=16; wide.height=4; wide.format=1; wide.luminance=true; wide.stride=64; // 64 bytes
    TextureCopy narrow; narrow.width=8; narrow.height=4; narrow.format=1; narrow.luminance=true; narrow.stride=32; // 32 bytes
    const auto lookup=[&](GlesRenderer& r,std::uint32_t image){f.bp(0x8b,image);r.draw_direct(f.decoder.state(),f.command(),f.memory);r.wait_until_idle();};
    const std::uint32_t rgba_16x8=15u|(7u<<10)|(6u<<20), i8_16x4=0x100c0f, i8_8x4=0x100c07, rgba_8x4=7u|(3u<<10)|(6u<<20);
    // What a readback of a copy returns from the fake, stored as the CPU encoder stores it.
    const auto stored=[](const TextureCopy& p){
        const unsigned width=p.destination_width(),height=p.destination_height();
        std::vector<std::uint8_t> pixels(std::size_t(width)*height*4);
        for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x)for(unsigned k=0;k<4;++k)
            pixels[(std::size_t(y)*width+x)*4+k]=std::uint8_t(((std::size_t(y)*width+x)*4+k)%251);
        alignas(32) std::array<std::uint8_t,512> out{};
        store_texture_copy(p,{pixels.data(),pixels.size()},out.data(),out.size());
        return out;
    };
    {
        GlesRenderer renderer; lookup(renderer,i8_8x4);
        alignas(32) std::array<std::uint8_t,512> bytes{};
        const auto reads=fake::read_pixels;
        renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
        lookup(renderer,rgba_16x8);
        renderer.copy_texture_resident(wide,bytes.data(),bytes.size(),0x8000);
        lookup(renderer,i8_16x4);
        renderer.copy_texture_resident(narrow,bytes.data(),bytes.size(),0x8000);
        lookup(renderer,i8_8x4);
        auto s=renderer.stats().direct;
        check(s.resident_hits==3 && s.materialized==0 && fake::read_pixels==reads && bytes==std::array<std::uint8_t,512>{},
              "copies replacing the start of earlier copies neither read back nor write memory");
        renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
        lookup(renderer,rgba_8x4);
        s=renderer.stats().direct;
        check(s.materialized==1 && fake::read_pixels==reads+1,"a copy covering the chain retires it: a lookup materializes the new copy alone");
    }
    fake::map_pattern=true; fake::read_pattern_row=16;
    for(const bool stamps:{false,true}){
        GlesLimits limits; limits.direct.stamp_resident_copies=stamps;
        GlesRenderer renderer(limits); lookup(renderer,i8_8x4);
        alignas(32) std::array<std::uint8_t,512> bytes{};
        renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
        renderer.copy_texture_resident(wide,bytes.data(),bytes.size(),0x8000);
        const auto reads=fake::read_pixels;
        lookup(renderer,rgba_16x8);
        const auto older=stored(rgba),newer=stored(wide);
        check(renderer.stats().direct.materialized==2 && fake::read_pixels==reads+2 &&
              std::equal(bytes.begin(),bytes.begin()+64,newer.begin()) && std::equal(bytes.begin()+64,bytes.end(),older.begin()+64),
              "a lookup of the earlier copy's surviving bytes gets them exactly, beside the newer copy's");
        lookup(renderer,rgba_16x8);
        check(renderer.stats().direct.materialized==2,"materialized surviving bytes are ordinary memory afterwards");
    }
    {
        GlesLimits limits; limits.direct.stamp_resident_copies=true;
        GlesRenderer renderer(limits); lookup(renderer,i8_8x4);
        alignas(32) std::array<std::uint8_t,512> bytes{};
        renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
        renderer.copy_texture_resident(wide,bytes.data(),bytes.size(),0x8000);
        std::fill(bytes.begin()+256,bytes.begin()+288,0x11);
        const auto before=bytes;
        lookup(renderer,rgba_16x8);
        check(renderer.stats().direct.materialized==2 && std::equal(bytes.begin()+64,bytes.end(),before.begin()+64) &&
              std::equal(bytes.begin(),bytes.begin()+64,stored(wide).begin()),
              "a CPU write over the earlier copy's surviving bytes keeps the game's memory there");
        renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
        renderer.copy_texture_resident(wide,bytes.data(),bytes.size(),0x8000);
        renderer.release_resident(0x8000,512);
        const auto reads=fake::read_pixels;
        lookup(renderer,rgba_16x8);
        check(renderer.stats().direct.materialized==2 && fake::read_pixels==reads,"released ranges drop earlier copies too");
    }
    fake::map_pattern=false; fake::read_pattern_row=0;
}
// Host transfers (DMA on the game's behalf) over a resident copy see memory as the console has
// it: a read gets the copy's bytes, a write replaces them, and bytes a write leaves keep the copy's.
void dma_over_resident_copies() {
    Fixture f; f.memory.bytes.resize(512,0xa5);
    TextureCopy rgba; rgba.width=16; rgba.height=8; rgba.format=6; rgba.stride=256; // 512 bytes
    const std::uint32_t rgba_16x8=15u|(7u<<10)|(6u<<20), i8_8x4=0x100c07;
    const auto lookup=[&](GlesRenderer& r,std::uint32_t image){f.bp(0x8b,image);r.draw_direct(f.decoder.state(),f.command(),f.memory);r.wait_until_idle();};
    std::vector<std::uint8_t> pixels(16*8*4);
    for(std::size_t i=0;i<pixels.size();++i) pixels[i]=std::uint8_t(i%251);
    alignas(32) std::array<std::uint8_t,512> stored{};
    store_texture_copy(rgba,{pixels.data(),pixels.size()},stored.data(),stored.size());
    fake::map_pattern=true; fake::read_pattern_row=16;
    GlesRenderer renderer; lookup(renderer,i8_8x4);
    alignas(32) std::array<std::uint8_t,512> bytes{};
    check(!renderer.resident_in(bytes.data(),bytes.size()),"no copy is resident before the first");

    renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
    check(renderer.resident_in(bytes.data()+500,4) && !renderer.resident_in(bytes.data()+512,64),"the copy's destination is resident");
    auto reads=fake::read_pixels; auto s=renderer.stats().direct;
    renderer.before_dma_write(bytes.data(),bytes.size());
    bytes.fill(0x33);
    lookup(renderer,rgba_16x8);
    auto t=renderer.stats().direct;
    check(t.resident_hits==s.resident_hits && t.materialized==s.materialized && t.dma_overwritten==s.dma_overwritten+1 &&
          fake::read_pixels==reads && std::all_of(bytes.begin(),bytes.end(),[](std::uint8_t b){return b==0x33;}),
          "a lookup after a transfer wrote over a copy reads the transfer's bytes, not the copy");
    check(!renderer.resident_in(bytes.data(),bytes.size()),"a copy a transfer wrote over is no longer resident");

    renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
    s=renderer.stats().direct;
    renderer.before_dma_read(bytes.data()+100,4);
    t=renderer.stats().direct;
    check(t.materialized==s.materialized+1 && fake::read_pixels==reads+1 && bytes==stored,
          "a transfer reading part of a copy gets the copy's bytes");
    renderer.before_dma_read(bytes.data(),bytes.size());
    check(renderer.stats().direct.materialized==t.materialized && fake::read_pixels==reads+1,
          "a materialized copy is ordinary memory for later transfers");

    bytes.fill(0);
    renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
    renderer.before_dma_write(bytes.data()+256,64);
    std::fill(bytes.begin()+256,bytes.begin()+320,0x44);
    s=renderer.stats().direct;
    lookup(renderer,rgba_16x8);
    t=renderer.stats().direct;
    check(t.resident_hits==s.resident_hits && t.materialized==s.materialized+1 && fake::read_pixels==reads+2 &&
          std::equal(bytes.begin(),bytes.begin()+256,stored.begin()) && std::equal(bytes.begin()+320,bytes.end(),stored.begin()+320) &&
          std::all_of(bytes.begin()+256,bytes.begin()+320,[](std::uint8_t b){return b==0x44;}),
          "a lookup of a partly written copy keeps the written bytes and gets the copy's others");

    bytes.fill(0);
    renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
    renderer.before_dma_write(bytes.data()+256,256);
    check(renderer.resident_in(bytes.data(),256),"a copy's unwritten bytes stay resident");
    renderer.before_dma_write(bytes.data(),256);
    s=renderer.stats().direct;
    lookup(renderer,rgba_16x8);
    t=renderer.stats().direct;
    check(!renderer.resident_in(bytes.data(),bytes.size()) && t.materialized==s.materialized && fake::read_pixels==reads+2 &&
          bytes==std::array<std::uint8_t,512>{},"transfers writing all of a copy in parts drop it");

    renderer.copy_texture_resident(rgba,bytes.data(),bytes.size(),0x8000);
    renderer.before_dma_write(bytes.data(),64);
    std::fill(bytes.begin(),bytes.begin()+64,0x55);
    renderer.before_dma_read(bytes.data()+64,448);
    check(renderer.stats().direct.materialized==t.materialized+1 && std::equal(bytes.begin()+64,bytes.end(),stored.begin()+64) &&
          std::all_of(bytes.begin(),bytes.begin()+64,[](std::uint8_t b){return b==0x55;}),
          "a transfer reading a partly written copy gets the copy's remaining bytes beside the written ones");
    fake::map_pattern=false; fake::read_pattern_row=0;
}
void stamped_resident_copies() {
    GlesLimits limits; limits.direct.stamp_resident_copies=true;
    GlesRenderer renderer(limits); Fixture f; f.memory.bytes.resize(64,0xa5); f.bp(0x8b,0x100c0f);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    TextureCopy p; p.width=16; p.height=4; p.format=1; p.luminance=true; p.stride=64;
    alignas(32) std::array<std::uint8_t,64> bytes{};
    const std::array<std::uint8_t,64> zero{};
    const auto reads=fake::read_pixels;
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    check(fake::read_pixels==reads && bytes!=zero,"stamped copy overwrites its destination without a readback");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    auto s=renderer.stats().direct;
    check(s.resident_hits==1 && s.materialized==0,"intact stamps sample the resident copy");
    const auto stamped=bytes;
    std::fill(bytes.begin()+32,bytes.end(),0x11);
    const auto reads_before=fake::read_pixels;
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_hits==1 && s.materialized==1,"a later CPU write ends sampling and retires the copy");
    check(std::equal(bytes.begin(),bytes.begin()+32,stamped.begin()) &&
          std::all_of(bytes.begin()+32,bytes.end(),[](std::uint8_t b){return b==0x11;}) && fake::read_pixels==reads_before,
          "a copy with a broken stamp writes nothing and reads nothing back");
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    const auto first=bytes;
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    check(bytes!=first,"each copy stamps its destination anew");
    bytes.fill(0x22);
    f.bp(0x8b,0x100c07);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    check(renderer.stats().direct.materialized==2 && std::all_of(bytes.begin(),bytes.end(),[](std::uint8_t b){return b==0x22;}),
          "a fully overwritten copy materializes nothing");
}
// Written-back copies (GlesRenderer::write_back): read back into a buffer without a wait (packed
// ones together, before the next display copy or a landing that needs them), their bytes stored
// once landed as materializing would, and still sampled on the GPU.
void written_back_copies() {
    GlesRenderer renderer; Fixture f; f.memory.bytes.resize(64,0xa5); f.bp(0x8b,0x100c0f);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    TextureCopy p; p.width=16; p.height=4; p.format=8; p.stride=64;
    alignas(32) std::array<std::uint8_t,64> bytes{}; bytes.fill(0x11);
    // An R8 copy is packed into its own tiled bytes on the GPU, so the readback (the fake maps a
    // pack buffer as (offset + i) % 251) is what memory gets.
    alignas(32) std::array<std::uint8_t,64> expected{};
    for (std::size_t i=0;i<expected.size();++i) expected[i]=std::uint8_t(i%251);
    const auto all=[&](std::uint8_t v){ return std::all_of(bytes.begin(),bytes.end(),[v](std::uint8_t b){return b==v;}); };
    fake::map_pattern=true;
    renderer.write_back(0x8000,64,true);
    const auto reads=fake::read_pixels, draws=fake::draws;
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    check(renderer.write_backs_issued()==1 && fake::read_pixels==reads && all(0x11),
          "a written-back R8 copy waits to be read back with others; memory keeps its bytes until it lands");
    check(renderer.land_write_backs(1,true) && fake::read_pixels==reads+1 && fake::pack_pbo_seen!=0 && fake::pack_required==64 &&
          fake::draws>draws && bytes==expected && renderer.stats().write_backs==1,
          "a landing that needs it packs it, reads it back into a buffer and stores the copy's bytes");
    check(renderer.land_write_backs(1,false) && renderer.stats().write_backs==1,"a copy lands once");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    auto s=renderer.stats().direct;
    check(s.resident_hits==1 && s.materialized==0 && fake::read_pixels==reads+1,"the landed copy is still sampled on the GPU");
    f.bp(0x8b,0x400c07);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.materialized==1 && fake::read_pixels==reads+1 && bytes==expected,"materializing a landed copy reads nothing back");
    f.bp(0x8b,0x100c0f);
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    bytes[5]^=0xff;
    const auto written=bytes;
    check(renderer.land_write_backs(2,true) && bytes==written && renderer.stats().write_backs_dropped==1,
          "a copy whose memory the game changed before it landed writes nothing");
    bytes.fill(0x11);
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    check(all(0x11),"memory keeps its bytes until the copy lands");
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    check(bytes==expected && renderer.stats().write_backs==2 && renderer.stats().write_backs_dropped==1,
          "a copy into memory an earlier copy has not reached yet lands that one first");
    check(renderer.land_write_backs(4,true) && bytes==expected && renderer.stats().write_backs==3 &&
          renderer.stats().write_backs_dropped==1,"the newer one lands after it");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_hits==2,"the newer landed copy is sampled on the GPU");
    renderer.write_back(0x8000,64,false);
    const auto before=fake::read_pixels;
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    check(renderer.write_backs_issued()==4 && fake::read_pixels==before,"copies outside write-back ranges stay on the GPU only");
    // Two packed copies into separate ranges are read back in one buffer, stacked.
    alignas(32) std::array<std::uint8_t,64> other{}; other.fill(0x33); bytes.fill(0x22);
    alignas(32) std::array<std::uint8_t,64> second{};
    for (std::size_t i=0;i<second.size();++i) second[i]=std::uint8_t((64+i)%251);
    renderer.write_back(0x8000,64,true); renderer.write_back(0x9000,64,true);
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    renderer.copy_texture_resident(p,other.data(),other.size(),0x9000);
    check(renderer.land_write_backs(6,true) && fake::read_pixels==before+1 && fake::pack_required==128 && bytes==expected &&
          other==second && renderer.stats().write_backs==5,"packed copies are read back together and land each its own rows");
    // Without a landing that needs it, a packed copy is read back once 2 ms pass without another.
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    check(renderer.land_write_backs(7,false) && fake::read_pixels==before+2 && renderer.stats().write_backs==6,
          "a packed copy is read back after a quiet 2 ms");
    fake::map_pattern=false;
}
// Copies whose bytes the caller computed (GlesRenderer::copy_texture_known): memory takes them at
// once, nothing is rendered or read back, lookups read memory, and a written-back copy into the
// same memory before it lands first.
void known_copies() {
    GlesRenderer renderer; Fixture f; f.memory.bytes.resize(64,0xa5); f.bp(0x8b,0x100c0f);
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    TextureCopy p; p.width=16; p.height=4; p.format=8; p.stride=64;
    alignas(32) std::array<std::uint8_t,64> bytes{}; bytes.fill(0x11);
    alignas(32) std::array<std::uint8_t,64> contents{}; contents.fill(0x5a);
    fake::map_pattern=true;
    renderer.write_back(0x8000,64,true);
    const auto reads=fake::read_pixels;
    const auto copies=renderer.stats().direct.resident_copies;
    renderer.copy_texture_known(p,bytes.data(),bytes.size(),0x8000,contents.data());
    check(bytes==contents && renderer.write_backs_issued()==0 && renderer.stats().known_copies==1 &&
          renderer.land_write_backs(0,true) && fake::read_pixels==reads && renderer.stats().direct.resident_copies==copies,
          "a copy with known bytes stores them at once and renders and reads nothing");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    auto s=renderer.stats().direct;
    check(s.resident_hits==0 && s.materialized==0 && fake::read_pixels==reads,"lookups read the known copy from memory");
    renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
    check(bytes==contents && renderer.write_backs_issued()==1,"a written-back copy after it waits to be read back");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    check(renderer.stats().direct.resident_hits==1,"the written-back copy is sampled on the GPU");
    contents.fill(0x6b);
    renderer.copy_texture_known(p,bytes.data(),bytes.size(),0x8000,contents.data());
    check(renderer.stats().write_backs==1 && bytes==contents && renderer.stats().known_copies==2 &&
          renderer.write_backs_issued()==1,"a known copy lands the earlier written-back copy first, then stores its own bytes");
    renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
    s=renderer.stats().direct;
    check(s.resident_hits==1 && s.materialized==0 && fake::read_pixels==reads+1,"the resident copy it replaced is dropped; lookups read memory");
    fake::map_pattern=false;
}
// JFWDisplay::clearEfb on every draw path: the Z texel becomes the fragment depth, the depth
// test runs ALWAYS with writes, and the bias is a uniform of the program.
void z_texture_clear() {
    fake::track_uniforms = true;
    const auto fragment_depth = [](std::size_t first) {
        for (auto i = first; i < fake::shader_sources.size(); ++i)
            if (fake::shader_sources[i].find("gl_FragDepth=float(gxZ)/16777216.0;") != std::string::npos) return true;
        return false;
    };
    const auto bias = [] { return fake::uniform_values.at(fake::uniform_locations.at({fake::current_program, "uGxZBias"}))[0]; };
    for (const auto shading : {DirectShading::fast, DirectShading::exact}) {
        GlesLimits limits; limits.direct.shading = shading; limits.direct.background_programs = false;
        GlesRenderer renderer(limits); Fixture f; jfw_clear_efb(f, {{0x20, 0x40, 0x60, 0xff}}, shading == DirectShading::fast);
        const auto sources = fake::shader_sources.size(); const auto before = fake::draws;
        fake::depth_test = GL_FALSE; fake::depth_func = GL_NEVER; fake::depth_mask = GL_FALSE;
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
        check(fake::draws == before + 1 && renderer.stats().direct.texture_uploads == 1, "the JFWDisplay clear draws with its Z24X8 map");
        check(fragment_depth(sources), "the direct program writes the Z texel as fragment depth");
        check(fake::depth_test && fake::depth_func == GL_ALWAYS && fake::depth_mask, "late ALWAYS depth test with writes");
        check(bias() == 0, "zero bias uploaded");
        const auto misses = renderer.stats().direct.program_misses;
        f.bp(0xf4, 0x123456);
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
        check(fake::draws == before + 2 && renderer.stats().direct.program_misses == misses && bias() == 0x123456,
              "a bias change updates the uniform, not the program");
    }
    GlesRenderer renderer; Fixture f; jfw_clear_efb(f, {{0x20, 0x40, 0x60, 0xff}});
    f.bp(0xf4, 0x654321);
    const auto sources = fake::shader_sources.size(); const auto before = fake::draws;
    fake::depth_test = GL_FALSE; fake::depth_func = GL_NEVER; fake::depth_mask = GL_FALSE;
    renderer.draw(f.decoder.state(), f.command(), f.memory);
    check(fake::draws == before + 1 && fragment_depth(sources) && fake::depth_test && fake::depth_func == GL_ALWAYS &&
          fake::depth_mask && bias() == 0x654321, "the packet path draws the clear with its Z texture");
    fake::track_uniforms = false;
}
// Luigi's Mansion's intro: in an RGBA6 frame the SDK selects Z24 for a depth copy, whose
// clear leaves the EFB in the RGB8 layout, then draws RGBA6 again and copies the result.
// Exact shading converts the EFB back before that draw; fast shading never reinterprets, so
// the later RGBA6 copy reads what the fast programs drew.
void format_after_depth_copy() {
    for (const auto shading : {DirectShading::fast, DirectShading::exact}) {
        const unsigned exact = shading == DirectShading::exact;
        GlesLimits limits; limits.direct.shading = shading; limits.direct.background_programs = false;
        GlesRenderer renderer(limits); Fixture f;
        f.bp(0x41, 0xf4a8); f.bp(0x43, 0x41); // No blending: exact RGBA6 blending needs framebuffer fetch.
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
        check(renderer.stats().format_conversions == exact, "only exact shading converts the RGB8 EFB for RGBA6");
        TextureCopy depth; depth.width = 8; depth.height = 4; depth.format = 11; depth.depth = true; depth.stride = 64;
        EfbClear clear; clear.rectangle = {0, 452, 8, 4}; clear.color_write = true; depth.clear = clear;
        alignas(32) std::array<std::uint8_t, 64> z{};
        renderer.copy_texture_resident(depth, z.data(), z.size(), 0x8000); renderer.wait_until_idle();
        const auto cleared = renderer.stats().format_conversions;
        check(cleared == 2 * exact, "only exact shading converts for the Z24 clear");
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
        check(renderer.stats().format_conversions == cleared + exact, "exact shading restores the RGBA6 layout before drawing");
        TextureCopy color; color.width = 8; color.height = 4; color.format = 4; color.rgba6 = true; color.stride = 64;
        alignas(32) std::array<std::uint8_t, 64> texels{};
        renderer.copy_texture_resident(color, texels.data(), texels.size(), 0x9000); renderer.wait_until_idle();
        check(renderer.stats().format_conversions == cleared + exact, "the RGBA6 copy reinterprets nothing it was drawn in");
    }
}
// Same-size copies of the rows below the frame fill up to eight targets per draw, their clears
// after them. One whose source a queued copy clears, or whose memory one fills, waits for the next pass.
void strip_copy_runs() {
    alignas(32) static std::array<std::uint8_t, 64 * 1024> bytes{};
    const auto tile = [](int x, bool cleared) {
        TextureCopy p; p.x = x; p.y = 456; p.width = 32; p.height = 32; p.format = 6; p.stride = 512; p.strip = true; p.rgba6 = true;
        if (cleared) {
            EfbClear c; c.strip_rectangle = {x, 40, 32, 32}; c.color_write = c.alpha_write = c.rgba6 = true;
            p.clear = c;
        }
        return p;
    };
    const auto copy = [](GlesRenderer& r, const TextureCopy& p, int slot) {
        const auto offset = std::size_t(slot) * 4096;
        r.copy_texture_resident(p, bytes.data() + offset, 4096, 0x8000 + std::uint32_t(offset));
    };
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    const auto start = [](GlesRenderer& r, Fixture& f) { r.draw_direct(f.decoder.state(), f.command(), f.memory); r.wait_until_idle(); };
    {
        GlesRenderer renderer(limits); Fixture f; start(renderer, f);
        const auto blits = fake::blits, draws = fake::draws, clears = fake::clears;
        for (int i = 0; i < 10; ++i) copy(renderer, tile(i * 32, true), i);
        check(fake::draws == draws, "clearing strip copies wait for the next renderer call");
        renderer.wait_until_idle();
        check(fake::blits == blits && fake::draws == draws + 2 && fake::array_targets.size() == 2 &&
              renderer.stats().merged_copies == 8 && renderer.stats().texture_copies == 10, "ten strip copies are two draws");
        check(fake::last_ivec2s == std::vector<std::array<GLint, 2>>{{256, 71}, {288, 71}}, "each target reads its own rectangle, top row first");
        check(fake::clears == clears, "the clears wait for the strip's next use");
        renderer.peek_color(5, 500);
        check(fake::clears == clears + 10, "and all run then");
    }
    {
        GlesRenderer renderer(limits); Fixture f; start(renderer, f);
        const auto draws = fake::draws;
        for (int i = 0; i < 9; ++i) copy(renderer, tile(i * 32, true), i);
        renderer.wait_until_idle();
        check(fake::draws == draws + 2 && fake::array_targets.size() == 2, "nine copies are passes of seven and two");
    }
    {
        GlesRenderer renderer(limits); Fixture f; start(renderer, f);
        auto blits = fake::blits, draws = fake::draws;
        copy(renderer, tile(0, true), 0);
        copy(renderer, tile(16, true), 1);
        renderer.wait_until_idle();
        check(fake::blits == blits + 2 && fake::draws == draws, "a copy over a queued copy's clear renders after it");
        blits = fake::blits;
        copy(renderer, tile(0, true), 0);
        copy(renderer, tile(64, false), 1);
        copy(renderer, tile(0, false), 2);
        renderer.wait_until_idle();
        check(fake::blits == blits + 1 && fake::draws == draws + 1, "a second copy of a cleared tile renders after its clear");
        draws = fake::draws;
        blits = fake::blits;
        copy(renderer, tile(0, false), 0);
        copy(renderer, tile(16, false), 1);
        renderer.wait_until_idle();
        check(fake::blits == blits && fake::draws == draws + 1, "overlapping copies without clears share a pass");
        draws = fake::draws;
        copy(renderer, tile(0, true), 0);
        copy(renderer, tile(64, true), 0);
        renderer.wait_until_idle();
        check(fake::blits == blits + 2 && fake::draws == draws, "a copy into a queued copy's memory renders after it");
        blits = fake::blits;
        auto narrow = tile(64, true); narrow.width = 16; narrow.clear->strip_rectangle.width = 16;
        copy(renderer, tile(0, true), 0);
        copy(renderer, narrow, 1);
        renderer.wait_until_idle();
        check(fake::blits == blits + 2 && fake::draws == draws, "copies of another size take a pass of their own");
        blits = fake::blits;
        auto frame = tile(64, false); frame.y = 0; frame.strip = false;
        copy(renderer, tile(0, true), 0);
        copy(renderer, frame, 1);
        renderer.wait_until_idle();
        check(fake::blits == blits + 2 && fake::draws == draws, "a copy of the frame's rows does not join them");
    }
    {
        fake::draw_buffer_limit = 4;
        GlesRenderer renderer(limits); Fixture f; start(renderer, f);
        const auto draws = fake::draws;
        for (int i = 0; i < 8; ++i) copy(renderer, tile(i * 32, true), i);
        renderer.wait_until_idle();
        check(fake::draws == draws + 2 && fake::array_targets.size() == 4, "a driver with four draw buffers gets four targets per draw");
        fake::draw_buffer_limit = 8;
    }
}
// Resident copies with nothing between them render in one pass when only their targets differ:
// one blit into every target's draw buffer, or one copy program writing each target.
void merged_copies() {
    alignas(32) std::array<std::uint8_t, 4096> bytes{};
    const auto copy = [](int format, int x) {
        TextureCopy p; p.x = x; p.width = 16; p.height = 8; p.format = format; p.stride = 256; return p;
    };
    {
        GlesLimits limits; limits.direct.shading = DirectShading::fast;
        GlesRenderer renderer(limits); Fixture f;
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
        auto blits = fake::blits;
        renderer.copy_texture_resident(copy(6, 0), bytes.data(), 512, 0x8000);
        renderer.copy_texture_resident(copy(4, 0), bytes.data() + 512, 512, 0x8200);
        check(fake::blits == blits, "queued copies wait for the next renderer call");
        renderer.wait_until_idle();
        auto s = renderer.stats();
        check(fake::blits == blits + 1 && fake::blit_targets.size() == 2 && fake::blit_targets[0] != fake::blit_targets[1] &&
              s.texture_copies == 2 && s.merged_copies == 1, "two blit copies of one rectangle are one blit into both targets");
        blits = fake::blits;
        renderer.copy_texture_resident(copy(7, 0), bytes.data(), 512, 0x8000);
        renderer.copy_texture_resident(copy(8, 0), bytes.data() + 512, 512, 0x8200);
        renderer.wait_until_idle();
        const auto a8 = fake::swizzles[fake::blit_targets.at(0)], r8 = fake::swizzles[fake::blit_targets.at(1)];
        check(fake::blits == blits + 1 && a8 == std::array<GLint, 4>{GL_ONE, GL_ONE, GL_ONE, GL_ONE} &&
              r8 == std::array<GLint, 4>{GL_RED, GL_RED, GL_RED, GL_RED}, "each merged target samples its own copy's channels");
        renderer.copy_texture_resident(copy(6, 0), bytes.data(), 512, 0x8000);
        renderer.copy_texture_resident(copy(4, 0), bytes.data() + 512, 512, 0x8200);
        const auto before = fake::draws;
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
        check(fake::blits == blits + 2 && fake::draws_at_blit == before && fake::draws > before,
              "a draw after queued copies renders them first");
        blits = fake::blits;
        renderer.copy_texture_resident(copy(6, 0), bytes.data(), 512, 0x8000);
        renderer.wait_until_idle();
        renderer.copy_texture_resident(copy(4, 0), bytes.data() + 512, 512, 0x8200);
        renderer.wait_until_idle();
        check(fake::blits == blits + 2 && fake::blit_targets.size() == 1 && renderer.stats().merged_copies == 3,
              "a renderer call between copies keeps them apart");
        blits = fake::blits;
        renderer.copy_texture_resident(copy(6, 0), bytes.data(), 512, 0x8000);
        renderer.copy_texture_resident(copy(6, 16), bytes.data() + 512, 512, 0x8200);
        renderer.copy_texture_resident(copy(6, 16), bytes.data() + 1024, 512, 0x8400);
        renderer.copy_texture_resident(copy(6, 16), bytes.data() + 1024, 512, 0x8400);
        renderer.wait_until_idle();
        check(fake::blits == blits + 3 && renderer.stats().merged_copies == 4,
              "copies of another rectangle, or over a queued copy's memory, start a new pass");
        blits = fake::blits;
        const auto clears = fake::clears;
        TextureCopy cleared = copy(6, 0);
        EfbClear clear; clear.rectangle = {0, 456 - 8, 16, 8}; clear.color_write = true; cleared.clear = clear;
        renderer.copy_texture_resident(copy(6, 0), bytes.data(), 512, 0x8000);
        renderer.copy_texture_resident(cleared, bytes.data() + 512, 512, 0x8200);
        check(fake::blits == blits + 1 && fake::blit_targets.size() == 2, "a copy that clears renders at once, with the copies before it");
        renderer.copy_texture_resident(copy(6, 0), bytes.data() + 1024, 512, 0x8400);
        renderer.wait_until_idle();
        check(fake::blits == blits + 2 && fake::blit_targets.size() == 1 && fake::clears > clears,
              "and the copy after its clear reads the cleared EFB in a pass of its own");
        renderer.copy_texture_resident(copy(6, 0), bytes.data(), 512, 0x8000);
        renderer.copy_texture_resident(copy(6, 0), bytes.data() + 512, 512, 0x8200);
        renderer.copy_texture_resident(copy(6, 0), bytes.data() + 1024, 512, 0x8400);
        renderer.copy_texture_resident(copy(6, 0), bytes.data() + 1536, 512, 0x8600);
        renderer.copy_texture_resident(copy(6, 0), bytes.data() + 2048, 512, 0x8800);
        renderer.wait_until_idle();
        check(fake::blit_targets.size() == 1 && renderer.stats().merged_copies == 5 + 3, "at most four targets share a pass");
        TextureCopy left = copy(6, 0), right = copy(6, 16);
        EfbClear tile; tile.color_write = true;
        tile.rectangle = {0, 456 - 8, 16, 8}; left.clear = tile;
        tile.rectangle = {16, 456 - 8, 16, 8}; right.clear = tile;
        // The first clear sets the EFB's format, which clears that change it do at once; later
        // rounds reuse the spare targets of earlier ones instead of creating them.
        for (int round = 0; round < 4; ++round) {
            renderer.copy_texture_resident(left, bytes.data(), 512, 0x8000);
            renderer.copy_texture_resident(right, bytes.data() + 512, 512, 0x8200);
            renderer.present(640, 480);
        }
        const auto waiting = fake::clears, blits_before = fake::blits;
        renderer.copy_texture_resident(left, bytes.data(), 512, 0x8000);
        renderer.copy_texture_resident(right, bytes.data() + 512, 512, 0x8200);
        renderer.wait_until_idle();
        check(fake::blits == blits_before + 2 && fake::clears_at_blit == waiting && fake::clears == waiting,
              "clearing copies of other rectangles read the EFB with the earlier clears still waiting");
        renderer.present(640, 480);
        check(fake::clears == waiting + 2, "and the next renderer call runs them");
    }
    {
        GlesRenderer renderer; Fixture f;
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
        const auto sources = fake::shader_sources.size();
        renderer.copy_texture_resident(copy(6, 0), bytes.data(), 512, 0x8000);
        renderer.copy_texture_resident(copy(6, 0), bytes.data() + 512, 512, 0x8200);
        const auto draws = fake::draws;
        renderer.wait_until_idle();
        check(fake::draws == draws + 1 && fake::array_targets.size() == 2 && fake::array_targets[0] != fake::array_targets[1] &&
              renderer.stats().merged_copies == 1, "two identical program copies are one draw into both targets");
        const auto& gone = fake::invalidated_textures;
        check(std::find(gone.begin(), gone.end(), fake::array_targets[0]) != gone.end() &&
              std::find(gone.begin(), gone.end(), fake::array_targets[1]) != gone.end(),
              "a copy program invalidates the targets it overwrites");
        bool outputs = false;
        for (auto i = sources; i < fake::shader_sources.size(); ++i)
            outputs = outputs || fake::shader_sources[i].find("layout(location=1) out vec4 color1;") != std::string::npos;
        check(outputs, "the merged copy program writes a second output");
        renderer.copy_texture_resident(copy(6, 0), bytes.data(), 512, 0x8000);
        renderer.copy_texture_resident(copy(4, 0), bytes.data() + 512, 512, 0x8200);
        renderer.wait_until_idle();
        check(fake::draws == draws + 3 && fake::array_targets.size() == 1, "program copies of other formats render apart");
    }
}
// A copy whose clear rewrites the whole EFB depth leaves the depth the copy does not read
// dead before the pass ends: it is invalidated. Partial clears, clears that keep depth and
// depth copies (which read it) keep it.
void copy_clear_invalidation() {
    GlesRenderer renderer; Fixture f;
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    alignas(32) std::array<std::uint8_t, 0x96000> bytes{};
    auto copy = [&](int width, int height, bool depth, bool depth_write, bool color_write, bool alpha_write) {
        TextureCopy p; p.width = width; p.height = height; p.format = depth ? 11 : 4; p.depth = depth; p.stride = ((width + 3) / 4) * 32;
        EfbClear clear; clear.rectangle = {0, 456 - height, width, height};
        clear.depth_write = depth_write; clear.color_write = color_write; clear.alpha_write = alpha_write; p.clear = clear;
        fake::invalidated.clear(); fake::invalidated_framebuffers.clear();
        renderer.copy_texture_resident(p, bytes.data(), bytes.size(), 0x8000); renderer.wait_until_idle();
        std::vector<GLenum> efb;
        for (std::size_t i = 0; i < fake::invalidated.size(); ++i)
            if (fake::invalidated_framebuffers[i] != fake::array_framebuffer) efb.push_back(fake::invalidated[i]);
        return efb;
    };
    check(copy(640, 456, false, true, true, false) == std::vector<GLenum>{GL_DEPTH_ATTACHMENT}, "a full colour copy and clear invalidates depth");
    check(copy(320, 456, false, true, true, false).empty(), "a partial clear invalidates nothing");
    check(copy(640, 456, false, false, true, false).empty(), "a clear that keeps depth invalidates nothing");
    check(copy(640, 456, true, true, true, true) == std::vector<GLenum>{GL_COLOR_ATTACHMENT0}, "a full depth copy and colour clear invalidates colour");
    check(copy(640, 456, true, true, true, false).empty(), "colour stays while its alpha is kept");
    check(renderer.stats().invalidations == 2, "invalidations are counted");
}
void direct_batched_draws() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    const auto before = fake::draws;
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    f.f(3, 10.0f);
    f.bp(0xe2, 100u | (200u << 12));
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.batched_draws == 2 && s.submissions == 1 && fake::draws == before + 1,
          "draws differing in their position matrix and TEV registers merge");
    check(s.uniform_blocks == 1 && s.state_plans == 1, "batched draws share one uniform block and one state plan");
    const std::size_t stride = 64;
    check(fake::submitted_vertices.size() >= 8 * stride, "batched vertices streamed");
    auto at_float = [&](std::size_t offset) { float v; std::memcpy(&v, fake::submitted_vertices.data() + offset, 4); return v; };
    auto at_short = [&](std::size_t offset) { std::int16_t v; std::memcpy(&v, fake::submitted_vertices.data() + offset, 2); return v; };
    check(at_float(0) == 100.0f && at_float(4 * stride) == 110.0f && at_float(4 * stride + 4) == 100.0f,
          "positions are transformed by each draw's own matrix");
    check(at_short(32 + 8) == 0 && at_short(4 * stride + 32 + 8) == 100 && at_short(4 * stride + 32 + 14) == 200,
          "TEV registers travel with each draw's vertices");
    f.bp(0xf3, 0x3f0011);
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.state_plans == 2 && s.submissions == 2, "other BP state splits batches");
    f.xf(0x1040, 1u << 2); // Texgen 0 from position (ABC1).
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.wait_until_idle();
    check(renderer.stats().direct.batched_draws == 3, "position texgens keep the object-space path");
}
// Resident Evil 4 draws particles as unlit quads whose layout carries a normal; nbt: N, B and T.
void use_normals(Fixture& f, bool nbt = false) {
    f.cp(0x50, (1u << 9) | (1u << 11) | (1u << 13));
    f.cp(0x70, 1u | (4u << 1) | (std::uint32_t{nbt} << 9) | (4u << 10) | (1u << 13) | (5u << 14) | (1u << 21) | (4u << 22));
    std::vector<std::uint8_t> with;
    for (unsigned v = 0; v < 4; ++v) {
        with.insert(with.end(), f.vertices.begin() + v * 32, f.vertices.begin() + v * 32 + 12);
        for (unsigned n = 0; n < (nbt ? 3u : 1u); ++n) for (unsigned k = 0; k < 3; ++k) append_float(with, k == (2 + n) % 3 ? 1.0f : 0.0f);
        with.insert(with.end(), f.vertices.begin() + v * 32 + 12, f.vertices.begin() + v * 32 + 32);
    }
    f.vertices = std::move(with);
}
GlesLimits batching_limits() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast; limits.direct.background_programs = false;
    return limits;
}
// Tiles drawn one after the other into one strip rectangle take places side by side in a target of
// their own, and their copies share a pass. The strip gets what is left when something needs it.
void strip_tiles() {
    alignas(32) static std::array<std::uint8_t, 16 * 1024> bytes{};
    const auto copy = [](GlesRenderer& r, int slot, bool cleared, unsigned format = 5, int width = 32, int height = 32) {
        TextureCopy p; p.y = 456; p.width = width; p.height = height; p.format = format;
        p.stride = width * (format == 8 ? 4 : 8); p.strip = p.rgba6 = true;
        if (cleared) {
            EfbClear c; c.strip_rectangle = {0, 72 - height, width, height}; c.color_write = c.alpha_write = c.depth_write = c.rgba6 = true;
            p.clear = c;
        }
        r.copy_texture_resident(p, bytes.data() + slot * 2048, 2048, 0x8000 + std::uint32_t(slot) * 2048);
    };
    const auto corners = [](Fixture& f) {
        const float at[4][2] = {{0, 0}, {640, 0}, {640, 456}, {0, 456}};
        for (unsigned v = 0; v < 4; ++v) {
            std::vector<std::uint8_t> word;
            for (float value : at[v]) append_float(word, value);
            std::copy(word.begin(), word.end(), f.vertices.begin() + v * 32);
        }
    };
    const auto draw = [](GlesRenderer& r, Fixture& f) { r.draw_direct(f.decoder.state(), f.command(), f.memory); };
    const auto start = [&](Fixture& f) { corners(f); f.strip_area(0, 0, 32, 32); f.bp(0x43, 1); f.bp(0x40, 0); f.bp(0x41, 0x18); };
    const auto passes = [] { return fake::array_draws.size(); };
    {
        GlesRenderer renderer(batching_limits()); Fixture f; start(f);
        f.full_opaque_quad(); f.bp(0x43, 1); f.bp(0x41, 0x18);
        const auto blits = fake::blits;
        auto before = passes();
        for (int i = 0; i < 3; ++i) { draw(renderer, f); copy(renderer, i, i != 1); }
        renderer.wait_until_idle();
        check(passes() == before, "the copies of tiles wait for the next use of the EFB");
        renderer.peek_color(5, 5);
        auto s = renderer.stats();
        check(s.direct.strip_tiles == 3 && s.texture_copies == 3 && s.merged_copies == 2, "three tiles of one rectangle and their copies");
        check(passes() == before + 1 && fake::array_targets.size() == 3 && fake::blits == blits, "the copies are one draw");
        check(fake::last_ivec2s == std::vector<std::array<GLint, 2>>{{0, 71}, {32, 71}, {64, 71}}, "each reads its tile's place");
        const auto clears = fake::clears;
        before = passes();
        renderer.peek_color(5, 460);
        check(fake::clears == clears + 2 && passes() == before, "clears after the copies leave no tile for the strip");
        draw(renderer, f);
        renderer.wait_until_idle();
        check(passes() == before, "a tile waits for the strip's next use");
        renderer.peek_color(5, 460);
        check(passes() == before + 1, "which draws it there");
        before = passes();
        for (int i = 0; i < 2; ++i) { draw(renderer, f); copy(renderer, 0, true); }
        renderer.peek_color(5, 5);
        check(passes() == before + 1 && fake::array_targets.size() == 2, "two copies into the same memory keep a target each");
        before = passes();
        draw(renderer, f);
        f.bp(0x41, 0x18 | 1); // Blended: needs what the strip holds.
        f.strip_area(16, 0, 32, 32);
        renderer.wait_until_idle();
        draw(renderer, f);
        renderer.wait_until_idle();
        s = renderer.stats();
        check(s.direct.strip_tiles == 7 && passes() == before + 1, "a draw that reads the strip finds the tiles there");
    }
    {
        GlesRenderer renderer(batching_limits()); Fixture f; start(f);
        const auto before = passes();
        draw(renderer, f); copy(renderer, 0, false, 8, 8, 4);
        renderer.wait_until_idle();
        check(passes() == before && !renderer.stats().direct.resident_hits, "the first tile samples memory");
        draw(renderer, f);
        renderer.wait_until_idle();
        const auto s = renderer.stats().direct;
        check(s.resident_hits == 1 && s.strip_tiles == 2 && passes() == before + 1, "a waiting copy renders before a tile samples it");
    }
    {
        GlesRenderer renderer(batching_limits()); Fixture f; start(f);
        const auto tiles = [&] { draw(renderer, f); renderer.wait_until_idle(); return renderer.stats().direct.strip_tiles; };
        check(tiles() == 1, "a quad over its scissor is a tile");
        f.bp(0x41, 0x08); check(tiles() == 1, "one that keeps alpha is not");
        f.bp(0x41, 0x18 | 1 | 4u << 8 | 5u << 5); check(tiles() == 1, "nor a blended one");
        f.bp(0x41, 0x18); f.bp(0x40, 0x07); check(tiles() == 1, "nor one that tests depth");
        f.bp(0x40, 0); draw(renderer, f); f.bp(0x40, 0x07);
        check(tiles() == 1, "nor one with a later draw that tests a depth no draw replaced");
        f.bp(0x40, 0); draw(renderer, f); f.bp(0x40, 0x1f);
        check(tiles() == 1, "nor one that writes it");
        f.bp(0x40, 0x1f); draw(renderer, f); f.bp(0x40, 0x07);
        check(tiles() == 2, "replacing depth first is fine");
        f.bp(0x40, 0); f.bp(0xf3, 7u << 16 | 4u << 19 | 0x10); check(tiles() == 2, "an alpha test may keep pixels");
        f.bp(0xf3, 0x3f0000); f.f(0x1020, 1.5f / 640); check(tiles() == 2, "nor may the quad end inside the scissor");
        f.f(0x1020, 2.0f / 640); f.xf(0x1026, 0); check(tiles() == 2, "nor have perspective");
    }
}
void direct_uniform_deltas() {
    fake::track_uniforms = true;
    GlesRenderer renderer(batching_limits()); Fixture f;
    f.xf(0x1040, 1u << 2); // Object-space texgen keeps these draws out of particle batches.
    f.bp(0xe2, 100u | (200u << 12));
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    f.f(3, 10);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    renderer.wait_until_idle();
    const auto first_program = fake::current_program;
    const auto location = fake::uniform_locations.at({first_program, "uGxTevRegisters[1]"});
    check(std::abs(fake::uniform_values.at(location)[0] - 100.0 / 255) < 1e-6,
          "direct uniforms use the recorded TEV value");
    const auto updates = fake::uniform_updates;
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    renderer.wait_until_idle();
    check(fake::uniform_updates == updates, "new segments retain unchanged per-program uniforms");
    f.bp(0xf3, 0x3e0011);
    f.bp(0xe2, 80u | (160u << 12));
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    f.bp(0xf3, 0x3f0000);
    f.bp(0xe2, 100u | (200u << 12));
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    f.f(3, 20);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    renderer.wait_until_idle();
    check(fake::current_program == first_program &&
          std::abs(fake::uniform_values.at(location)[0] - 100.0 / 255) < 1e-6,
          "interleaved programs keep independent uniform delta chains");
    fake::track_uniforms = false;
}
void direct_state_plan_cache() {
    GlesRenderer renderer(batching_limits()); Fixture f;
    f.xf(0x1040, 1u << 2);
    for (unsigned frame = 0; frame < 3; ++frame) {
        for (unsigned color : {10u, 20u, 10u}) {
            f.bp(0xe2, color | (color << 12));
            renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
        }
        renderer.wait_until_idle();
    }
    const auto stats = renderer.stats().direct;
    check(stats.state_misses == 1 && stats.state_hits >= 6, "changing TEV colours reuse state plans across segments");
    f.f(0x101c, 8388608);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    check(renderer.stats().direct.state_misses == stats.state_misses + 1, "viewport change cannot reuse a cached raster plan");
}
void direct_group_results() {
    GlesRenderer renderer; Fixture f; const auto draw = f.command();
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    auto before = renderer.stats().direct;
    check(before.state_plans == 1 && before.state_reuses == 1, "equal draws retain one immutable segment state");
    f.bp(0xf3, 0x3f0011);
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    auto after = renderer.stats().direct;
    check(after.raster_plan_hits == before.raster_plan_hits + 1 &&
          after.texture_plan_hits == before.texture_plan_hits + 1,
          "alpha-reference changes reuse independent raster and texture results");
    const auto image = f.decoder.state().bp(0x83);
    f.bp(0x83, image ^ 1);
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    before = renderer.stats().direct;
    check(before.raster_plan_hits == after.raster_plan_hits + 1 && before.texture_plan_hits == after.texture_plan_hits,
          "texture changes preserve raster results but rebuild texture descriptors");
    f.bp(0x83, image);
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    after = renderer.stats().direct;
    check(after.state_plans == before.state_plans && after.state_reuses == before.state_reuses + 1,
          "returning to a state reuses its retained segment index without another copy");
    f.bp(0x88, f.decoder.state().bp(0x88) ^ 1);
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    before = renderer.stats().direct;
    check(before.texture_plan_hits == after.texture_plan_hits + 1 && before.raster_plan_hits == after.raster_plan_hits + 1,
          "an unused texture map preserves both planning groups");
    after = before;
    f.f(0x101c, 8388608);
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    before = renderer.stats().direct;
    check(before.texture_plan_hits == after.texture_plan_hits + 1 && before.raster_plan_hits == after.raster_plan_hits,
          "viewport changes preserve texture results and rebuild raster state");
    f.bp(0xc0, f.decoder.state().bp(0xc0) ^ 1);
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    after = renderer.stats().direct;
    check(after.raster_plan_hits == before.raster_plan_hits + 1 && after.texture_plan_hits == before.texture_plan_hits + 1,
          "programs with equal raster and sampling policies share group results");
    before = after;
    f.bp(0x22, f.decoder.state().bp(0x22) ^ 1);
    f.bp(0x3e, f.decoder.state().bp(0x3e) ^ 1);
    f.bp(0x10, f.decoder.state().bp(0x10) ^ 1);
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    after = renderer.stats().direct;
    check(after.raster_plan_hits == before.raster_plan_hits + 1 && after.texture_plan_hits == before.texture_plan_hits + 1,
          "triangle line width and unused coordinate or indirect controls preserve group results");
    renderer.wait_until_idle();
}
void split_stream_geometry() {
    struct Arrays : test::Memory {
        std::vector<std::uint8_t> positions;
        std::uint64_t generation = 1;
        MemoryArrayView array_view(std::uint32_t address) override {
            if (address != 0x1000 && address != 0x2000) return {};
            return {{positions.data(), positions.size()}, 0, false, generation};
        }
        SourceIdentity source_identity(const void* data, std::size_t) override { return {data, generation}; }
    };
    GlesLimits limits; limits.direct.geometry_min_vertices = 100000;
    GlesRenderer renderer(limits); Fixture f; Arrays memory; memory.bytes = f.memory.bytes;
    const auto original = f.vertices;
    f.cp(0x50, (2u << 9) | (1u << 13)); f.cp(0xa0, 0x1000); f.cp(0xb0, 12);
    f.vertices.clear();
    for (unsigned repeat = 0; repeat < 3; ++repeat) for (unsigned v = 0; v < 4; ++v) {
        f.vertices.push_back(v);
        f.vertices.insert(f.vertices.end(), original.begin() + v * 32 + 12, original.begin() + (v + 1) * 32);
        f.vertices[f.vertices.size() - 20] ^= repeat;
    }
    for (unsigned v = 0; v < 4; ++v)
        memory.positions.insert(memory.positions.end(), original.begin() + v * 32, original.begin() + v * 32 + 12);
    auto draw = f.command(); draw.vertex_count = 12;
    const auto verify = [&] {
        renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
        std::vector<std::uint8_t> vertices; std::vector<std::uint32_t> indices;
        const auto format = stream_format(draw.layout);
        check(bool(append_stream_vertices(f.decoder.state(), draw, memory, format, vertices, indices, 0)), "fresh split reference");
        check(indices.size() == fake::split_indices.size(), "persistent split index count");
        for (std::size_t i = 0; i < indices.size(); ++i)
            check(!std::memcmp(vertices.data() + indices[i] * format.stride,
                               fake::split_vertices.data() + fake::split_indices[i] * format.stride, format.stride),
                  "split vertex fetch matches fresh interleaved conversion");
    };
    const auto start = fake::split_draws;
    verify(); const auto uploads = fake::static_buffer_uploads;
    check(fake::split_draws == start + 1, "cached twelve-vertex draw uses split GPU streams");
    verify();
    check(fake::static_buffer_uploads == uploads, "unchanged static attributes and indices stay on GPU");
    memory.positions[3] ^= 1; ++memory.generation; verify();
    check(fake::static_buffer_uploads == uploads, "position changes stream only the dynamic prefix");
    f.cp(0xa0, 0x2000); verify();
    check(fake::static_buffer_uploads == uploads, "moving equal array bases retains static GPU data");
    f.vertices[1] ^= 1; ++memory.generation; verify();
    check(fake::static_buffer_uploads == uploads + 1, "payload mutation replaces immutable static data and indices");
    draw.primitive = 0x90; verify();
    check(fake::static_buffer_uploads == uploads + 2, "topology change gets independent persistent indices");
    std::vector<std::vector<std::uint8_t>> payloads(4100, f.vertices);
    for (const auto& payload : payloads) {
        auto next = draw; next.vertices = {payload.data(), payload.size()};
        f.bp(0xe2, (&payload - payloads.data()) & 1 ? 1 : 2); // Keeps neighbours apart.
        renderer.draw_direct(f.decoder.state(), next, memory);
    }
    renderer.wait_until_idle();
    verify();
    check(fake::split_draws >= start + payloads.size(), "CPU cache eviction retains buffers until queued draws finish");
    check(fake::split_misaligned == 0, "split vertex bindings start on 64-byte boundaries");
}
void large_split_stream_indices() {
    struct Arrays : test::Memory {
        std::vector<std::uint8_t> positions;
        MemoryArrayView array_view(std::uint32_t address) override {
            if (address != 0x1000) return {};
            return {{positions.data(), positions.size()}, 0, false, 1};
        }
        SourceIdentity source_identity(const void* data, std::size_t) override { return {data, 1}; }
    };
    Fixture f; f.full_opaque_quad(); f.cp(0x50, (3u << 9) | (1u << 13)); f.cp(0x60, 0);
    f.cp(0x70, 1u | (3u << 1) | (1u << 13) | (5u << 14));
    f.cp(0xa0, 0x1000); f.cp(0xb0, 6); f.xf(0x103f, 0); f.bp(0, 0x10);
    Arrays memory; memory.bytes = f.memory.bytes;
    for (unsigned i = 0; i < 32768; ++i) memory.positions.insert(memory.positions.end(), {0,100,0,100,255,255});
    std::vector<std::uint8_t> fifo;
    for (unsigned i = 0; i < 65536; ++i) {
        if (i == 32768) fifo.insert(fifo.end(), {0x80, 0x80, 0});
        fifo.insert(fifo.end(), {static_cast<std::uint8_t>((i & 32767) >> 8), static_cast<std::uint8_t>(i),
                               static_cast<std::uint8_t>(i >> 15), 32, 64, 255});
    }
    auto draw = f.command(); draw.vertices = {fifo.data(), fifo.size()}; draw.vertex_count = 32768;
    const PrimitiveRun runs[] = {{0x80, 32768, 0}, {0x80, 32768, 32768 * 6 + 3}};
    draw.runs = runs; draw.run_count = 2;
    GlesLimits limits; limits.direct.geometry_min_vertices = 1000000;
    GlesRenderer renderer(limits); const auto before = fake::split_draws;
    renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    check(fake::split_draws == before + 1 && fake::submitted_index_type == GL_UNSIGNED_INT,
          "large merged streams use persistent 32-bit indices");
    check(*std::max_element(fake::split_indices.begin(), fake::split_indices.end()) == 65535 && fake::split_vertices.size() == 65536 * 16,
          "persistent indices address the last distinct tuple without narrowing the range");
}
void shared_state_snapshots() {
    GlesRenderer renderer; Fixture f; const auto draw = f.command();
    for (unsigned color = 0; color < 32; ++color) {
        f.bp(0xe2, color | (color << 12));
        renderer.draw_direct(f.decoder.state(), draw, f.memory);
    }
    const auto stats = renderer.stats().direct;
    check(stats.state_plans == 32 && stats.raster_snapshots == 1,
          "per-draw TEV changes share an immutable raster snapshot");
    check(stats.state_snapshot_bytes < stats.state_plans * sizeof(DirectDrawState) / 4,
          "retained state copies are bounded by shared groups and compact draw values");
    renderer.wait_until_idle();
}
void wrapped_coordinates() {
    for (auto shading : {DirectShading::exact, DirectShading::fast}) {
        GlesLimits limits; limits.direct.shading = shading;
        GlesRenderer renderer(limits); Fixture f;
        f.bp(0x10, 1u << 13); // Wrap S, without a matrix or an indirect lookup.
        fake::track_uniforms = true;
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
        renderer.wait_until_idle();
        const auto location = fake::uniform_locations.at({fake::current_program, "uGxImageSize[0]"});
        check(fake::uniform_values[location][0] == 8 && fake::uniform_values[location][1] == 4,
              "coordinate wrapping reads the image size without an indirect lookup");
        f.bp(0x8b, 0x100c03);
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
        renderer.wait_until_idle();
        check(fake::uniform_values[location][0] == 4, "a resized wrapped image updates its uniform");
        fake::track_uniforms = false;
    }
}
void unread_indirect_matrices() {
    GlesRenderer renderer; Fixture f; const auto draw = f.command();
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    const auto before = renderer.stats().direct;
    f.bp(0x08, f.decoder.state().bp(0x08) ^ 1);
    renderer.draw_direct(f.decoder.state(), draw, f.memory);
    const auto after = renderer.stats().direct;
    check(after.state_misses == before.state_misses && after.state_hits == before.state_hits + 1,
          "an indirect matrix the program never reads keeps the state plan");
    renderer.wait_until_idle();
}
void unchanged_registers_keep_the_state() {
    GlesRenderer renderer; Fixture f; const auto draw = f.command();
    const auto plans = [&] { renderer.draw_direct(f.decoder.state(), draw, f.memory); return renderer.stats().direct.state_plans; };
    const auto first = plans();
    check(plans() == first, "a draw without register writes keeps the state");
    f.bp(0xf3, f.decoder.state().bp(0xf3) ^ 1);
    check(plans() == first + 1, "an alpha reference write reaches the next draw");
    f.f(0x101c, 8388608);
    check(plans() == first + 2, "a viewport write reaches the next draw");
    renderer.wait_until_idle();
    check(plans() == first + 3, "a new segment records its own state");
    renderer.wait_until_idle();
}
void state_equality_ignores_padding() {
    const auto equal = [](auto sample, const char* message) {
        using T = decltype(sample);
        alignas(T) unsigned char low[sizeof(T)], high[sizeof(T)];
        std::memset(low, 0, sizeof low); std::memset(high, 0xff, sizeof high);
        auto* a = new (low) T; auto* b = new (high) T;
        *a = sample; *b = sample;
        check(*a == *b, message);
        a->~T(); b->~T();
    };
    equal(DirectRasterState{}, "raster states compare by value");
    equal(DirectTextureState{}, "texture states compare by value");
    equal(TevUniforms{}, "TEV uniforms compare by value");
}
void direct_batched_normals() {
    std::vector<std::uint8_t> plain;
    {
        GlesRenderer renderer(batching_limits()); Fixture f;
        renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
        plain.assign(fake::submitted_vertices.begin(), fake::submitted_vertices.begin() + 4 * 64);
    }
    GlesRenderer renderer(batching_limits()); Fixture f; const auto original = f.vertices; use_normals(f);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.batched_draws == 1 && s.vertex_bytes == 4 * 64, "an unlit layout carrying a normal is batched");
    check(std::equal(plain.begin(), plain.end(), fake::submitted_vertices.begin()),
          "its batched vertices drop the normal and equal those of the same draw without one");
    const auto unbatched = [&](Fixture& from, const char* message) {
        const auto before = renderer.stats().direct;
        renderer.draw_direct(from.decoder.state(), from.command(), from.memory); renderer.wait_until_idle();
        const auto after = renderer.stats().direct;
        check(after.draws == before.draws + 1 && after.batched_draws == before.batched_draws, message);
    };
    f.xf(0x100e, 1u | 2u | (1u << 2) | (2u << 7)); // RGB0 lit by light 0, clamped diffuse.
    unbatched(f, "a lit layout stays out of batches");
    f.xf(0x100e, 1); f.xf(0x1040, (1u << 7) | (1u << 2)); // Texgen 0 from the normal (ABC1).
    unbatched(f, "texgens from the normal stay out of batches");
    f.xf(0x1040, 5u << 7);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    check(renderer.stats().direct.batched_draws == s.batched_draws + 1, "restored state batches again");
    Fixture e; use_normals(e, true);
    e.xf(0x1041, 1u << 4); // Texgen 1 embosses texgen 0 towards light 0.
    unbatched(e, "emboss stays out of batches");
    f.cp(0x50, (1u << 9) | (1u << 13));
    f.cp(0x70, 1u | (4u << 1) | (1u << 13) | (5u << 14) | (1u << 21) | (4u << 22));
    f.vertices = original;
    f.xf(0x100e, 1u | 2u | (1u << 2) | (2u << 7));
    unbatched(f, "a lit draw reading the latched normal stays out of batches");
}
void direct_batch_merging() {
    GlesRenderer renderer(batching_limits()); Fixture f;
    const auto draw = [&] { renderer.draw_direct(f.decoder.state(), f.command(), f.memory); };
    draw();
    f.bp(0x41, 0xf4a8); f.bp(0x41, 0xf4a9); // Blend mode changed and restored.
    f.xf(0x100e, 3); f.xf(0x100e, 1); // Channel control changed and restored.
    f.bp(0xfe, 0x00ffff); f.bp(0x41, 0xf4a9); // A masked write of the same value.
    f.f(3, 10.0f);
    draw();
    for (unsigned i = 0; i < 9; ++i) f.f(0x400 + i, 2.0f); // A normal matrix load.
    f.f(30 * 4, 5.0f); // A position row no texgen reads.
    f.f(3, 20.0f);
    draw();
    renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.batched_draws == 3 && s.submissions == 1, "same-value register writes and normal matrix loads keep one batch");
    check(s.state_plans == 1 && s.uniform_blocks == 1, "they share one state plan and one uniform block");
    draw();
    f.f(60 * 4, 2.0f); // The texture matrix texgens 0 and 1 read.
    draw(); renderer.wait_until_idle();
    auto t = renderer.stats().direct;
    check(t.state_plans == s.state_plans + 1 && t.uniform_blocks == s.uniform_blocks + 2 && t.submissions == s.submissions + 2,
          "a texture matrix the texgens read splits the batch");
    draw();
    f.bp(0xe0, (1u << 23) | 0x10); // Konst register 0.
    draw(); renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.state_plans == t.state_plans + 2 && s.uniform_blocks == t.uniform_blocks + 1 && s.submissions == t.submissions + 2,
          "a konst colour change splits the batch");
}
void direct_batched_materials() {
    GlesRenderer renderer(batching_limits()); Fixture f;
    const auto sources = fake::shader_sources.size();
    f.xf(0x100e, 0); // RGB0 unlit with a register material; A0 keeps the vertex alpha.
    f.xf(0x100c, 0x11223344);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    f.xf(0x100c, 0x55667788);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.batched_draws == 2 && s.submissions == 1 && s.uniform_blocks == 1 && s.state_plans == 1,
          "draws differing in their unlit material colour merge");
    const std::size_t stride = 12 + 8 + 16 + 32;
    const auto& v = fake::submitted_vertices;
    const auto color = [&](std::size_t vertex, unsigned slot) {
        return std::array<std::uint8_t, 4>{{v[vertex * stride + 12 + slot * 4], v[vertex * stride + 13 + slot * 4],
                                            v[vertex * stride + 14 + slot * 4], v[vertex * stride + 15 + slot * 4]}};
    };
    check(v.size() >= 8 * stride && color(0, 0) == std::array<std::uint8_t, 4>{{0x11, 0x22, 0x33, 255}} &&
          color(1, 0) == std::array<std::uint8_t, 4>{{0x11, 0x22, 0x33, 192}} &&
          color(5, 0) == std::array<std::uint8_t, 4>{{0x55, 0x66, 0x77, 192}} && color(5, 1) == std::array<std::uint8_t, 4>{{255, 255, 255, 255}},
          "each draw's material colour travels in its vertex colour beside the vertex alpha");
    bool vertex_material = false;
    for (auto i = sources; i < fake::shader_sources.size(); ++i) {
        const auto& source = fake::shader_sources[i];
        if (source.find("a_register0") == std::string::npos) continue;
        vertex_material = source.find("vec4 material = round(a_color0*255.0)") != std::string::npos &&
                          source.find("u_material[0]") == std::string::npos;
    }
    check(vertex_material, "the batched program reads its material from the vertex colour");
    TransformUniforms block{};
    std::memcpy(reinterpret_cast<unsigned char*>(&block) + transform_shared_offset,
                fake::uniform_bytes.data() + fake::uniform_bindings.at(0).first, transform_shared_bytes);
    check(block.material[0] == TransformVector{} && block.material[1] == TransformVector{}, "GXTransform holds no material the program does not read");

    // Channel 0 reads vertex colour 1 when colour 0 is absent.
    Fixture g; g.cp(0x50, (1u << 9) | (1u << 15)); g.cp(0x70, 1u | (4u << 1) | (1u << 17) | (5u << 18) | (1u << 21) | (4u << 22));
    g.xf(0x100e, 0); g.xf(0x100c, 0x11223344);
    renderer.draw_direct(g.decoder.state(), g.command(), g.memory); renderer.wait_until_idle();
    check(renderer.stats().direct.batched_draws == s.batched_draws + 1 && color(1, 0) == std::array<std::uint8_t, 4>{{0x11, 0x22, 0x33, 192}} &&
          color(1, 1) == std::array<std::uint8_t, 4>{{255, 255, 255, 255}}, "colour 0 then holds what channel 0 read");

    s = renderer.stats().direct;
    f.xf(0x100e, 2); // Lit without lights: the material stays a register.
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    f.xf(0x100c, 0x11223344);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    renderer.wait_until_idle();
    const auto lit = renderer.stats().direct;
    check(lit.batched_draws == s.batched_draws + 2 && lit.uniform_blocks == s.uniform_blocks + 1 &&
          lit.shared_blocks == s.shared_blocks + 2 && lit.submissions == s.submissions + 2,
          "a lit channel's register material splits batches with a new GXTransform block");
}
// A lit draw with a normal attribute whose texgens read rows 60 and 30: see direct_uniform_blocks.
void lit_two_matrices(Fixture& f) {
    use_normals(f);
    f.xf(0x100e, 2u | (1u << 2) | (2u << 7)); // RGB0 lit by light 0, clamped; register material and ambient.
    f.xf(0x100c, 0x11223344); f.xf(0x100a, 0x05060708);
    f.xf(0x603, 0x80604020);
    for (unsigned k = 0; k < 3; ++k) f.f(0x60a + k, 10.0f * (k + 1));
    for (unsigned i = 0; i < 9; ++i) f.f(0x400 + i, 0.5f + i);
    for (unsigned i = 0; i < 12; ++i) f.f(30 * 4 + i, 2.0f + i);
    f.xf(0x1018, (60u << 6) | (30u << 12));
}
bool same_lanes(GLintptr offset, unsigned row, const TransformVector& v, unsigned first = 0, unsigned end = 4) {
    return !std::memcmp(fake::uniform_bytes.data() + offset + row * 16 + first * 4, v.data() + first, (end - first) * 4);
}
// Unbatched draws pack the matrix rows they read into GXMatrices and share GXTransform, which
// is recorded again only when a lane the program reads changes.
void direct_uniform_blocks() {
    fake::uniform_alignment = 16; fake::uniform_bindings.clear();
    GlesRenderer renderer; Fixture f; lit_two_matrices(f);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.draws == 1 && s.batched_draws == 0 && s.uniform_blocks == 1 && s.shared_blocks == 1, "one draw records one block of each");
    const auto matrices = fake::uniform_bindings.at(2), shared = fake::uniform_bindings.at(0);
    check(matrices.second == GLsizeiptr(transform_matrix_bytes) && shared.second == GLsizeiptr(transform_shared_bytes) &&
          shared.first == 0 && matrices.first == GLintptr(transform_shared_bytes) &&
          fake::uniform_bytes.size() == transform_shared_bytes + transform_matrix_bytes && s.uniform_bytes == fake::uniform_bytes.size(),
          "blocks are bound at their declared sizes, the buffer padded to reach them");
    check(fake::uniform_bindings.count(3) == 0, "programs without post-transformed texgens bind no GXPost");
    // Position rows 0-2, normal rows 3-5, then texgen 0's rows 60-61 and texgen 1's rows 30-31.
    check(fake::matrix_latches[0] == (6u << 8 | 8u << 16 | 3u << 24) && fake::matrix_latches[1] == 0 && fake::matrix_latches[2] == 0,
          "the matrix indices name packed rows, the normal matrix in the top byte");
    TransformUniforms full; direct_transform_uniforms(f.decoder.state(), full);
    bool rows = true;
    for (unsigned k = 0; k < 3; ++k) rows = rows && same_lanes(matrices.first, k, full.position[k]) && same_lanes(matrices.first, 3 + k, full.normal[k]);
    for (unsigned k = 0; k < 2; ++k)
        rows = rows && same_lanes(matrices.first, 6 + k, full.position[60 + k]) && same_lanes(matrices.first, 8 + k, full.position[30 + k]);
    check(rows, "each packed row is, bit for bit, the row the full form holds at the original index");
    // GXTransform rows: projection 0-1, ambient 2-3, material 4-5, lights 6-45, latched vectors 46-48.
    bool read = same_lanes(0, 0, full.projection[0]) && same_lanes(0, 1, full.projection[1]) &&
                same_lanes(0, 2, full.ambient[0], 0, 3) && same_lanes(0, 4, full.material[0], 0, 3);
    for (unsigned k = 0; k < 5; ++k) read = read && same_lanes(0, 6 + k, (&full.lights[0].color)[k]);
    check(read, "GXTransform holds the projection, colours and light the program reads, bit for bit");

    // In one segment: matrix changes add only GXMatrices blocks; a read light, projection or
    // material lane adds a GXTransform block; unread lanes and lights add nothing.
    const auto before = renderer.stats().direct;
    const auto draw = [&] { renderer.draw_direct(f.decoder.state(), f.command(), f.memory); };
    for (float x : {1.0f, 2.0f, 3.0f}) { f.f(3, x); draw(); }
    f.xf(0x603, 0x10203040); draw();
    f.f(0x1020, 1.0f / 640); draw();
    f.xf(0x100c, 0x99887744); draw();
    f.xf(0x100c, 0x998877ff); draw(); // Material alpha: A0 reads the vertex colour.
    f.xf(0x613, 0x10203040); draw(); // Light 1 colour.
    renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.draws == before.draws + 8 && s.uniform_blocks == before.uniform_blocks + 3 && s.shared_blocks == before.shared_blocks + 4,
          "GXTransform is recorded once for draws sharing it and again for each read change");
    check(s.uniform_bytes - before.uniform_bytes == 4 * transform_shared_bytes + 3 * 160, "each matrix change adds its ten packed rows");

    // Post-transformed texgens read GXPost, recorded with GXTransform's rule.
    f.xf(0x1012, 1); f.xf(0x1050, 20); f.xf(0x1051, 20);
    for (unsigned i = 0; i < 12; ++i) f.f(0x500 + 20 * 4 + i, 1.0f + i);
    const auto plain = renderer.stats().direct;
    for (float x : {4.0f, 5.0f}) { f.f(3, x); draw(); }
    f.f(0x500 + 40 * 4, 9.0f); draw(); // A post row no texgen reads.
    renderer.wait_until_idle();
    s = renderer.stats().direct;
    const auto post = fake::uniform_bindings.at(3);
    direct_transform_uniforms(f.decoder.state(), full);
    bool post_rows = post.second == GLsizeiptr(transform_post_bytes) && std::size_t(post.first) + transform_post_bytes <= fake::uniform_bytes.size();
    for (unsigned k = 0; k < 3 && post_rows; ++k) post_rows = same_lanes(post.first, 20 + k, full.post[20 + k]);
    check(post_rows && s.shared_blocks == plain.shared_blocks + 2 && s.uniform_blocks == plain.uniform_blocks + 2,
          "GXPost holds the post rows read and is recorded once for the segment");
    fake::uniform_alignment = 0;
}
// Vertices with their own matrix indices read GXMatrices in the full form.
void direct_full_matrix_block() {
    GlesRenderer renderer; Fixture f;
    f.cp(0x50, 1u | (1u << 9) | (1u << 13));
    std::vector<std::uint8_t> with;
    for (unsigned v = 0; v < 4; ++v) {
        with.push_back(0);
        with.insert(with.end(), f.vertices.begin() + v * 32, f.vertices.begin() + v * 32 + 32);
    }
    f.vertices = std::move(with);
    f.f(0x400, 3.0f); f.f(0x500, 4.0f);
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    TransformUniforms full; direct_transform_uniforms(f.decoder.state(), full);
    const auto matrices = fake::uniform_bindings.at(2);
    check(renderer.stats().direct.uniform_blocks >= 1 && std::size_t(matrices.first) + transform_matrix_bytes <= fake::uniform_bytes.size() &&
          !std::memcmp(fake::uniform_bytes.data() + matrices.first, &full, transform_matrix_bytes),
          "the full form is the XF's position rows then its normal rows");
    const auto format = stream_format(f.command().layout);
    bool words = fake::submitted_vertices.size() >= 4u * format.stride;
    for (unsigned v = 0; v < 4 && words; ++v) {
        std::uint32_t word; std::memcpy(&word, fake::submitted_vertices.data() + v * format.stride + format.matrix_offset(), 4);
        words = word == (0u | 60u << 8 | 60u << 16 | 64u << 24);
    }
    check(format.matrices && words, "each vertex names its normal matrix by its full-form row");
}
// The fragment or vertex source of the last batched program compiled since sources.
std::string last_batched_fragment(std::size_t sources, bool vertex = false) {
    std::string found;
    for (auto i = sources; i < fake::shader_sources.size(); ++i)
        if (fake::shader_sources[i].find(vertex ? "flat out mediump vec4 gx_register0" : "flat in mediump vec4 gx_register0") != std::string::npos)
            found = fake::shader_sources[i];
    return found;
}
void direct_batched_zero_alpha() {
    GlesRenderer renderer(batching_limits()); Fixture f;
    const auto draw = [&] { renderer.draw_direct(f.decoder.state(), f.command(), f.memory); };
    auto sources = fake::shader_sources.size();
    f.bp(0xf3, (4u << 16) | (7u << 19)); // Alpha greater than 0, the fixture's source-alpha blend without depth or alpha writes.
    draw(); f.f(3, 10.0f); draw(); renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    auto fragment = last_batched_fragment(sources);
    check(s.zero_alpha_draws == 2 && s.batched_draws == 2 && s.submissions == 1, "alpha-tested source-alpha draws batch with zero alpha");
    check(fragment.find(")) color.a=0.0;") != std::string::npos && fragment.find("discard") == std::string::npos,
          "their alpha test keeps failing fragments with alpha 0 instead of discarding them");
    f.bp(0x41, 0xf429); // Destination factor one.
    draw(); renderer.wait_until_idle();
    check(renderer.stats().direct.zero_alpha_draws == s.zero_alpha_draws + 1, "additive source-alpha blending keeps zero alpha");
    const auto discards = [&](const char* message) {
        const auto before = renderer.stats().direct;
        sources = fake::shader_sources.size();
        draw(); renderer.wait_until_idle();
        const auto after = renderer.stats().direct;
        fragment = last_batched_fragment(sources);
        check(after.batched_draws == before.batched_draws + 1 && after.zero_alpha_draws == before.zero_alpha_draws &&
              (fragment.empty() || fragment.find(")) discard;") != std::string::npos), message);
    };
    f.bp(0x41, 0xf4a9); f.bp(0x40, 0x17); // Depth tested and written.
    discards("a depth-writing draw discards");
    f.bp(0x40, 0x16); // Written without the test: GL writes no depth.
    draw(); renderer.wait_until_idle();
    check(renderer.stats().direct.zero_alpha_draws == s.zero_alpha_draws + 2, "depth writes without the depth test keep zero alpha");
    f.bp(0x40, 0x06);
    f.bp(0x41, 0xf1a9); discards("a source factor other than source alpha discards");
    f.bp(0x41, 0xf469); discards("a destination factor reading the source colour discards");
    f.bp(0x41, 0xfca9); discards("subtraction discards");
    f.bp(0x41, 0xf4a9); f.bp(0x43, 1); f.bp(0x41, 0xf4b9); discards("alpha writes discard");
    f.bp(0x41, 0xf4a9); draw(); renderer.wait_until_idle();
    check(renderer.stats().direct.zero_alpha_draws == s.zero_alpha_draws + 3, "an alpha EFB without alpha writes keeps zero alpha");
    f.bp(0x43, 0); f.bp(0xf3, 0x3f0000);
    const auto plain = renderer.stats().direct.zero_alpha_draws;
    draw(); renderer.wait_until_idle();
    check(renderer.stats().direct.zero_alpha_draws == plain, "draws without an alpha test take no variant");
}
void direct_batched_vertex_fog() {
    auto limits = batching_limits(); limits.direct.vertex_fog = true;
    GlesRenderer renderer(limits); Fixture f;
    const auto draw = [&] { renderer.draw_direct(f.decoder.state(), f.command(), f.memory); };
    const auto has = [](const std::string& source, const char* text) { return source.find(text) != std::string::npos; };
    auto sources = fake::shader_sources.size();
    f.bp(0xf1, 4u << 21); // Exponential fog; every fixture vertex has eye depth -0.5.
    draw(); f.f(3, 10.0f); draw(); renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.vertex_fog_draws == 2 && s.batched_draws == 2 && s.submissions == 1, "batched draws of one depth fog per vertex and merge");
    auto vertex = last_batched_fragment(sources, true), fragment = last_batched_fragment(sources);
    check(has(vertex, "flat out highp float gx_fog;") && has(vertex, "gl_DepthRange") && has(vertex, "gx_fog=1.0-exp2(-8.0*fogX);") &&
          has(vertex, "uGxFog.x/max(uGxFog.y-gxFogZ*uGxFog.z,1e-9)"), "the vertex evaluates the fog factor at its window depth");
    check(has(fragment, "color.rgb=mix(color.rgb,uGxFogColor,gx_fog);") && !has(fragment, "uGxFog;") && !has(fragment, "gl_FragCoord.z"),
          "the fragment mixes with the flat factor");
    const auto per_fragment = [&](const char* message) {
        const auto before = renderer.stats().direct;
        sources = fake::shader_sources.size();
        draw(); renderer.wait_until_idle();
        const auto after = renderer.stats().direct;
        fragment = last_batched_fragment(sources);
        check(after.batched_draws == before.batched_draws + 1 && after.vertex_fog_draws == before.vertex_fog_draws &&
              (fragment.empty() || has(fragment, "gl_FragCoord.z")), message);
    };
    f.vertices[2 * 32 + 8] ^= 0x01; // One vertex at another depth.
    per_fragment("a draw whose vertices differ in depth fogs per fragment");
    f.vertices[2 * 32 + 8] ^= 0x01;
    f.bp(0xe8, 1u << 10); per_fragment("range adjustment fogs per fragment");
    f.bp(0xe8, 0);
    f.bp(0xf3, (4u << 16) | (7u << 19));
    sources = fake::shader_sources.size();
    draw(); renderer.wait_until_idle();
    fragment = last_batched_fragment(sources);
    check(renderer.stats().direct.vertex_fog_draws == s.vertex_fog_draws + 1 && renderer.stats().direct.zero_alpha_draws == 1 &&
          has(fragment, "gx_fog") && has(fragment, "color.a=0.0"), "vertex fog and zero alpha combine");

    GlesRenderer plain(batching_limits()); Fixture g; g.bp(0xf1, 4u << 21);
    plain.draw_direct(g.decoder.state(), g.command(), g.memory); plain.wait_until_idle();
    check(plain.stats().direct.batched_draws == 1 && plain.stats().direct.vertex_fog_draws == 0, "vertex fog is opt-in");
    check(bool(plan_direct_program(f.decoder.state(), f.command().layout, FramebufferFetch::none, DirectShading::fast, true, 0, false,
                                   batched_vertex_fog)), "the variant plans with fog");
    f.bp(0xf1, 0);
    check(!plan_direct_program(f.decoder.state(), f.command().layout, FramebufferFetch::none, DirectShading::fast, true, 0, false,
                               batched_vertex_fog), "the variant needs fog");
}
void direct_clip_culling() {
    for (const auto shading : {DirectShading::exact, DirectShading::fast}) {
        GlesLimits limits; limits.direct.shading = shading;
        GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
        renderer.draw_direct(f.decoder.state(), command, f.memory);
        renderer.wait_until_idle();
        auto s = renderer.stats().direct;
        check(s.culled_draws == 0 && s.submissions == 1, "visible draws are submitted");
        const auto bytes = s.vertex_bytes;
        const auto plans = s.state_plans;
        f.f(3, 2000.0f);
        renderer.draw_direct(f.decoder.state(), command, f.memory);
        renderer.wait_until_idle();
        s = renderer.stats().direct;
        check(s.culled_draws == 1 && s.submissions == 1 && s.vertex_bytes == bytes, "draws beyond a clip plane are dropped");
        check(s.state_plans == plans, "direct positions are culled before any state work");
        f.xf(0x1005, 1);
        renderer.draw_direct(f.decoder.state(), command, f.memory);
        renderer.wait_until_idle();
        check(renderer.stats().direct.culled_draws == 1, "clip-disabled draws are never culled");
    }
}
// A scissor reaching past the viewport is a guard-band rejection, unless the draw's
// screen bounds miss the scissor: then no pixel can be written and it is dropped silently.
void direct_guard_band_discard() {
    // The fixture quad lands on EFB x 251..314, y 200..222 inside a 200x100 viewport at 220,178.
    const auto setup = [](Fixture& f, int left, int top, int right, int bottom) {
        f.f(0x101a, 100); f.f(0x101b, -50);
        f.bp(0x20, std::uint32_t(left + 342) << 12 | std::uint32_t(top + 342));
        f.bp(0x21, std::uint32_t(right + 342) << 12 | std::uint32_t(bottom + 342));
    };
    const auto rejected = [](GlesRenderer& renderer, Fixture& f) {
        try { renderer.draw_direct(f.decoder.state(), f.command(), f.memory); }
        catch (const std::runtime_error& e) { return std::string(e.what()).find("guard-band") != std::string::npos; }
        return false;
    };
    const int misses[4][4] = {{0, 0, 240, 455}, {320, 0, 639, 455}, {0, 0, 639, 190}, {0, 230, 639, 455}};
    for (const auto shading : {DirectShading::exact, DirectShading::fast}) {
        GlesLimits limits; limits.direct.shading = shading;
        for (const auto& box : misses) {
            GlesRenderer renderer(limits); Fixture f; setup(f, box[0], box[1], box[2], box[3]);
            renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
            renderer.wait_until_idle();
            const auto s = renderer.stats().direct;
            check(s.culled_draws == 1 && s.submissions == 0 && !renderer.failed(), "draws missing the scissor are dropped silently");
        }
        GlesRenderer renderer(limits); Fixture f; setup(f, 0, 0, 639, 455);
        check(rejected(renderer, f), "draws overlapping a guard-band scissor are still rejected");
        GlesRenderer behind(limits); Fixture g; setup(g, 0, 0, 240, 455);
        g.xf(0x1005, 1); g.xf(0x1026, 0);
        for (unsigned i = 0; i < 4; ++i) {
            const float z = .5f; std::uint32_t bits; std::memcpy(&bits, &z, 4);
            for (unsigned b = 0; b < 4; ++b) g.vertices[i * 32 + 8 + b] = std::uint8_t(bits >> (24 - b * 8));
        }
        check(rejected(behind, g), "draws with W <= 0 are still rejected");
    }
}
void direct_indexed_clip_culling() {
    // Particle quads index a shared corner array and move through the position matrix.
    struct Positions : Memory {
        std::vector<std::uint8_t> corners;
        MemoryArrayView array_view(std::uint32_t address) override {
            if (address != 0x9000) return {};
            return {{corners.data(), corners.size()}, 0, 1};
        }
    };
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f;
    Positions memory;
    const float corners[4][3] = {{100, 100, -.5f}, {300, 100, -.5f}, {300, 200, -.5f}, {100, 200, -.5f}};
    for (const auto& corner : corners) for (float value : corner) append_float(memory.corners, value);
    f.cp(0x50, (2u << 9) | (1u << 13));
    f.cp(0xa0, 0x9000); f.cp(0xb0, 12);
    std::vector<std::uint8_t> records;
    for (unsigned i = 0; i < 4; ++i) {
        records.push_back(static_cast<std::uint8_t>(i));
        records.insert(records.end(), f.vertices.begin() + i * 32 + 12, f.vertices.begin() + i * 32 + 32);
    }
    auto command = f.command();
    command.vertices = {records.data(), records.size()};
    check(command.layout.stride == 21, "indexed position layout");
    renderer.draw_direct(f.decoder.state(), command, memory);
    renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.culled_draws == 0 && s.submissions == 1, "visible indexed draws are submitted");
    const auto plans = s.state_plans;
    f.f(3, 2000.0f);
    renderer.draw_direct(f.decoder.state(), command, memory);
    renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.culled_draws == 1 && s.state_plans == plans, "indexed positions are culled before any state work");

    // Signed bytes with one fraction bit, as particle corner arrays use.
    GlesRenderer bytes_renderer(limits); Fixture g;
    Positions small;
    const std::int8_t halves[4][3] = {{20, 20, -1}, {120, 20, -1}, {120, 120, -1}, {20, 120, -1}};
    for (const auto& corner : halves) for (auto value : corner) small.corners.push_back(static_cast<std::uint8_t>(value));
    g.cp(0x50, (2u << 9) | (1u << 13));
    g.cp(0x70, 1u | (1u << 1) | (1u << 4) | (1u << 13) | (5u << 14) | (1u << 21) | (4u << 22) | (1u << 30));
    g.cp(0xa0, 0x9000); g.cp(0xb0, 3);
    auto byte_command = g.command();
    byte_command.vertices = {records.data(), records.size()};
    bytes_renderer.draw_direct(g.decoder.state(), byte_command, small);
    bytes_renderer.wait_until_idle();
    s = bytes_renderer.stats().direct;
    check(s.culled_draws == 0 && s.submissions == 1, "visible byte positions are submitted");
    g.f(3, 2000.0f);
    bytes_renderer.draw_direct(g.decoder.state(), byte_command, small);
    bytes_renderer.wait_until_idle();
    check(bytes_renderer.stats().direct.culled_draws == 1, "byte positions are dequantized and culled early");
}
void direct_submission_thread() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    const auto before = fake::draws;
    std::thread::id gl_thread;
    renderer.start_submission([] {}, [&] { gl_thread = std::this_thread::get_id(); }, [] {});
    for (unsigned i = 0; i < 3; ++i) {
        f.f(3, 10.0f * i);
        renderer.draw_direct(f.decoder.state(), command, f.memory);
        renderer.wait_until_idle();
    }
    TextureCopy p; p.width = 8; p.height = 4; p.format = 1; p.luminance = true; p.stride = 32;
    alignas(32) std::array<std::uint8_t, 64> bytes{};
    renderer.copy_texture_resident(p, bytes.data(), bytes.size(), 0x8000);
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    const auto depth = renderer.peek_depth(10, 10);
    renderer.stop_submission();
    check(gl_thread != std::thread::id{} && gl_thread != std::this_thread::get_id(), "GL work ran on the submission thread");
    check(depth <= 0xffffff, "depth peeks return through the submission thread");
    const auto s = renderer.stats().direct;
    check(s.draws == 4 && s.submissions >= 2 && fake::draws > before, "recorded draws are submitted in order");
    check(s.resident_copies == 1, "resident copies are created on the submission thread");
}
// The fake context is shared, so GL calls of the two threads must not overlap here: the test holds the
// swap while the submission thread works.
void presentation_thread() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    std::mutex mutex; std::condition_variable changed;
    unsigned entered = 0, allowed = 0;
    std::thread::id gl_thread, swap_thread;
    renderer.set_swap([&] {
        std::unique_lock<std::mutex> lock(mutex);
        swap_thread = std::this_thread::get_id();
        ++entered; changed.notify_all();
        changed.wait(lock, [&] { return allowed >= entered; });
    });
    const auto swapping = [&](unsigned count) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(10), [&] { return entered >= count; });
    };
    const auto allow = [&](unsigned count) { std::lock_guard<std::mutex> lock(mutex); allowed = count; changed.notify_all(); };
    // A failed check must not leave the threads running into the renderer's destructor.
    struct Stop {
        decltype(allow)& all; GlesRenderer& renderer;
        ~Stop() { all(~0u); try { renderer.stop_submission(); } catch (...) {} }
    } stop{allow, renderer};
    bool bound = false, unbound = false;
    renderer.start_presentation([&] { bound = true; }, [&] { unbound = true; });
    rejects([&] { renderer.start_presentation([] {}, [] {}); }, "a second presentation thread is refused");
    renderer.start_submission([] {}, [&] { gl_thread = std::this_thread::get_id(); }, [] {});
    rejects([&] { renderer.present(640, 480); }, "the EFB is not presented beside a presentation thread");
    DisplayCopy copy; copy.width = 16; copy.height = 16; copy.stride = 64;
    copy.filter = {{0, 64, 0}}; copy.clamp_top = true; copy.clamp_bottom = true;
    alignas(32) std::array<std::uint8_t, 1024> first{}, second{};
    const FramebufferView shown{{first.data(), first.size()}, 16, 16, 64};
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.copy_display(copy, first.data(), first.size());
    fake::server_waited_fences.clear();
    renderer.present_framebuffer(shown, 640, 480);
    check(swapping(1), "the presentation thread swaps");
    check(fake::array_framebuffer == 0 && fake::server_waited_fences.size() == 1, "it draws the window once the XFB is written");
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.copy_display(copy, second.data(), second.size());
    renderer.peek_depth(10, 10);
    check(entered == 1, "GL work goes on while the swap blocks");
    const auto copies = renderer.stats().display_copies;
    const auto waits = fake::server_waited_fences.size();
    renderer.copy_display(copy, first.data(), first.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(fake::server_waited_fences.size() == waits, "a copy into the shown XFB waits for the swap");
    allow(1);
    renderer.peek_depth(10, 10);
    check(renderer.stats().display_copies == copies + 1 && fake::server_waited_fences.size() == waits + 1,
          "then for the GPU to have read it");
    allow(2);
    renderer.present_framebuffer(shown, 640, 480);
    renderer.stop_submission();
    check(entered == 2 && renderer.stats().presentations == 2, "stopping swaps the frame handed over");
    check(bound && unbound && swap_thread != gl_thread && swap_thread != std::this_thread::get_id(),
          "presentation runs on a thread of its own");
}
// Presentation waits for the frame frames_in_flight presentations back; sync points still read
// after every queued operation.
void frames_in_flight() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    rejects([&] { renderer.set_frames_in_flight(0); }, "no frames in flight is refused");
    rejects([&] { renderer.set_frames_in_flight(3); }, "three frames in flight are refused");
    const auto frame = [&] {
        renderer.draw_direct(f.decoder.state(), command, f.memory);
        renderer.end_frame();
        return fake::fences.back();
    };
    const auto first = frame();
    fake::waited_fences.clear();
    const auto second = frame();
    check(fake::waited_fences == std::vector<GLsync>{first}, "by default a frame waits for the previous one");
    renderer.set_frames_in_flight(2);
    fake::waited_fences.clear();
    const auto third = frame();
    check(fake::waited_fences.empty(), "with two frames in flight the next frame does not wait");
    frame();
    check(fake::waited_fences == std::vector<GLsync>{second}, "it waits for the frame two presentations back");
    fake::waited_fences.clear();
    frame();
    check(fake::waited_fences == std::vector<GLsync>{third}, "and so on");
    renderer.start_submission([] {}, [] {}, [] {});
    for (unsigned i = 0; i < 2; ++i) {
        renderer.draw_direct(f.decoder.state(), command, f.memory);
        renderer.end_frame();
    }
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.peek_color(10, 10);
    check(fake::draws_at_read == fake::draws, "a live peek reads after every queued draw");
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.peek_depth(10, 10);
    check(fake::draws_at_read == fake::draws, "so does a depth peek");
    renderer.stop_submission();
    renderer.set_frames_in_flight(1);
    fake::waited_fences.clear();
    frame();
    check(fake::waited_fences.size() == 2, "one frame in flight again waits for both queued frames");
}
// A skipped frame records its draws and drops them at end_frame, unless something read or wrote the EFB:
// later frames sample what a copy took from it.
void skipped_frames() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    const auto frame = [&](bool skip, unsigned draws, const std::function<void()>& middle = {}) {
        if (skip) renderer.skip_frame();
        for (unsigned i = 0; i < draws; ++i) {
            f.f(3, 10.0f * i);
            renderer.draw_direct(f.decoder.state(), command, f.memory);
            if (i == 0 && middle) middle();
        }
        renderer.end_frame();
    };
    auto before = fake::draws;
    frame(false, 3);
    check(fake::draws > before && renderer.stats().skipped_frames == 0 && renderer.stats().direct.dropped_draws == 0,
          "frames not marked skipped render and count nothing as skipped");
    before = fake::draws;
    const auto recorded = renderer.stats().direct.draws;
    frame(true, 3);
    auto s = renderer.stats();
    check(fake::draws == before && s.direct.draws == recorded + 3 && s.skipped_frames == 1 &&
              s.skipped_frames_rendered == 0 && s.direct.dropped_draws > 0,
          "a skipped frame records its draws and the GL thread runs none of them");
    frame(false, 3);
    check(fake::draws > before && renderer.stats().skipped_frames == 1, "the next frame renders again");

    TextureCopy p; p.width = 8; p.height = 4; p.format = 1; p.luminance = true; p.stride = 32;
    alignas(32) std::array<std::uint8_t, 64> bytes{};
    before = fake::draws;
    const auto dropped = renderer.stats().direct.dropped_draws;
    frame(true, 3, [&] { renderer.copy_texture_resident(p, bytes.data(), bytes.size(), 0x8000); });
    s = renderer.stats();
    check(fake::draws > before && s.skipped_frames == 2 && s.skipped_frames_rendered == 1 &&
              s.direct.dropped_draws == dropped && s.direct.resident_copies == 1,
          "a skipped frame with an EFB texture copy renders every draw, those after the copy too");
    before = fake::draws;
    renderer.skip_frame();
    renderer.begin_offscreen(); renderer.end_offscreen();
    f.f(3, 0.0f); renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.end_frame();
    check(fake::draws > before && renderer.stats().skipped_frames_rendered == 2, "an offscreen pass makes a skipped frame render");
    before = fake::draws;
    renderer.skip_frame();
    f.f(3, 0.0f); renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.peek_color(10, 10);
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    renderer.end_frame();
    check(fake::draws > before && renderer.stats().skipped_frames_rendered == 3, "so does an EFB peek");

    GlesLimits small = limits; small.direct.segment_bytes = 1;
    GlesRenderer filled(small); Fixture g; const auto filler = g.command();
    before = fake::draws;
    filled.skip_frame();
    g.f(3, 0.0f); filled.draw_direct(g.decoder.state(), filler, g.memory);
    g.f(3, 10.0f); filled.draw_direct(g.decoder.state(), filler, g.memory);
    filled.end_frame();
    check(fake::draws > before && filled.stats().skipped_frames_rendered == 1,
          "a frame that fills a segment before it ends renders");
}
void direct_texture_copy_readback() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    std::thread::id gl_thread;
    renderer.start_submission([] {}, [&] { gl_thread = std::this_thread::get_id(); }, [] {});
    const auto before = fake::draws;
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    TextureCopy p; p.width = 8; p.height = 4; p.format = 1; p.luminance = true; p.stride = 32;
    alignas(32) std::array<std::uint8_t, 64> bytes{};
    const auto reads = fake::read_pixels;
    renderer.copy_texture(p, bytes.data(), bytes.size());
    renderer.stop_submission();
    check(fake::read_pixels > reads && fake::read_thread == gl_thread, "direct texture copies read back on the submission thread");
    check(fake::draws_at_read > before, "direct texture copies read back after the draws recorded before them");
}
// A host worker that already runs GL; tasks run in the order they are posted.
struct HostThread {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::function<void()>> tasks;
    bool stopping = false;
    std::thread thread{[this] {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex);
                ready.wait(lock, [&] { return stopping || !tasks.empty(); });
                if (tasks.empty()) return;
                task = std::move(tasks.front()); tasks.pop_front();
            }
            task();
        }
    }};
    void post(std::function<void()> task) {
        { std::lock_guard<std::mutex> lock(mutex); tasks.push_back(std::move(task)); }
        ready.notify_one();
    }
    void run(const std::function<void()>& task) {
        std::promise<void> done;
        post([&] { task(); done.set_value(); });
        done.get_future().get();
    }
    ~HostThread() {
        { std::lock_guard<std::mutex> lock(mutex); stopping = true; }
        ready.notify_one(); thread.join();
    }
};
void host_thread_submission() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    HostThread host; std::unique_ptr<GlesRenderer> renderer; std::thread::id gl_thread;
    host.run([&] {
        renderer = std::make_unique<GlesRenderer>(limits);
        renderer->start_submission_on([&host](std::function<void()> task) { host.post(std::move(task)); });
        gl_thread = std::this_thread::get_id();
    });
    renderer->adopt_thread();
    Fixture f; const auto command = f.command(); const auto before = fake::draws;
    for (unsigned i = 0; i < 3; ++i) {
        f.f(3, 10.0f * i);
        renderer->draw_direct(f.decoder.state(), command, f.memory);
        renderer->end_frame();
    }
    bool presented = false;
    // Waited for: stop_submission waits only for submitted frame work, and present_into
    // throws on the host thread once submission has stopped.
    host.run([&] { renderer->present_into(0, 608, 448, 0, 0, 640, 480); presented = std::this_thread::get_id() == gl_thread; });
    rejects([&] { renderer->present_into(0, 640, 456, 0, 0, 640, 480); }, "present_into refuses the recording thread");
    renderer->stop_submission();
    host.run([] {});
    check(presented, "present_into runs on the host thread after the frame's work");
    const auto s = renderer->stats().direct;
    check(s.draws == 3 && fake::draws > before, "draws recorded here are submitted on the host thread");
}
// The recording thread waits once queued_tasks GL tasks are pending.
void queued_task_limit() {
    for (const std::size_t limit : {2, 6}) {
        GlesLimits limits; limits.direct.shading = DirectShading::fast; limits.queued_tasks = limit;
        HostThread host; std::unique_ptr<GlesRenderer> renderer; std::atomic<std::size_t> posted{0};
        host.run([&] {
            renderer = std::make_unique<GlesRenderer>(limits);
            renderer->start_submission_on([&](std::function<void()> task) { ++posted; host.post(std::move(task)); });
        });
        std::promise<void> gate;
        host.post([held = gate.get_future().share()] { held.wait(); });
        posted = 0;
        auto recording = std::async(std::launch::async, [&] {
            renderer->adopt_thread();
            for (unsigned i = 0; i < 12; ++i) renderer->end_frame();
            renderer->stop_submission();
        });
        const bool waited = recording.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout;
        const std::size_t held = posted;
        gate.set_value();
        recording.get();
        renderer->adopt_thread(); // Only the owner may destroy the renderer.
        renderer.reset();
        check(waited && held == limit && posted == 12, "recording waits at the queue limit");
    }
}
void shared_depth_snapshots() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    const int first = renderer.snapshot_efb();
    check(first >= 0 && renderer.snapshot_efb() == first, "an unchanged EFB shares its snapshot");
    renderer.release_snapshot(first);
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    const int second = renderer.snapshot_efb();
    check(second >= 0 && second != first, "a shared snapshot stays held until every holder releases it");
    renderer.release_snapshot(first);
    check(renderer.snapshot_efb() == second, "draws end sharing only for later snapshots");
    renderer.release_snapshots();
    check(renderer.snapshot_efb() == first, "released slots are reused");
}
void snapshot_layout() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    const int index = renderer.snapshot_efb();
    check(index >= 0 && fake::pack_required == 320 * 114 * 4, "snapshots read back quarter-resolution depth and colour");
    fake::map_pattern = true;
    renderer.select_snapshot(index);
    // Byte offset of EFB (x, y) in the readback: bottom-up rows of 160 depth then 160 colour texels.
    const auto at = [](int x, int y, bool color) { return std::uint32_t(((455 - y) / 4 * 320 + (color ? 160 : 0) + x / 4) * 4); };
    const auto byte = [](std::uint32_t offset) { return offset % 251; };
    const auto c = at(13, 7, true), d = at(13, 7, false), corner = at(639, 0, true);
    check(renderer.peek_color(13, 7) == (byte(c + 3) << 24 | byte(c) << 16 | byte(c + 1) << 8 | byte(c + 2)),
          "colour peeks read the second half of the row as ARGB");
    check(renderer.peek_depth(13, 7) == (byte(d) << 16 | byte(d + 1) << 8 | byte(d + 2)), "depth peeks read the first half");
    std::uint32_t value = 0;
    check(renderer.peek_color_snapshot(index, 639, 0, value) &&
          value == (byte(corner + 3) << 24 | byte(corner) << 16 | byte(corner + 1) << 8 | byte(corner + 2)),
          "the top-right pixel is the last texel of the readback");
    check(corner + 4 == 320 * 114 * 4, "the readback ends at the top-right colour texel");
    check(!renderer.peek_color_snapshot(index, 640, 0, value), "snapshot peeks outside the EFB decline");
    fake::map_pattern = false;
    renderer.release_snapshots();
    check(renderer.stats().live_peeks == 0 && renderer.stats().peeks == 2, "selected snapshots answer renderer peeks");
}
void full_resolution_snapshots() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast; limits.direct.snapshot_scale = 1;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    const int index = renderer.snapshot_efb();
    check(index >= 0 && fake::pack_required == 1280 * 456 * 4, "snapshot_scale 1 reads back every EFB pixel under fast shading");
    fake::map_pattern = true;
    // Bottom-up rows of 640 depth then 640 colour texels; neighbours are distinct samples.
    const auto at = [](int x, int y) { return std::uint32_t(((455 - y) * 1280 + 640 + x) * 4); };
    const auto byte = [](std::uint32_t offset) { return offset % 251; };
    renderer.select_snapshot(index);
    const std::uint32_t waited = renderer.peek_color(13, 7);
    std::uint32_t a = 0, b = 0;
    check(renderer.peek_color_snapshot(index, 13, 7, a) && renderer.peek_color_snapshot(index, 14, 7, b) && a != b && a == waited &&
          a == (byte(at(13, 7) + 3) << 24 | byte(at(13, 7)) << 16 | byte(at(13, 7) + 1) << 8 | byte(at(13, 7) + 2)),
          "full-resolution snapshots answer each pixel exactly");
    fake::map_pattern = false;
    renderer.release_snapshots();
    bool refused = false;
    GlesLimits bad; bad.direct.snapshot_scale = 3;
    try { GlesRenderer invalid(bad); } catch (const std::invalid_argument&) { refused = true; }
    check(refused, "snapshot scales other than 1, 2 and 4 are refused");
}
void half_resolution() {
    using Box = std::array<GLint, 4>;
    GlesLimits limits; limits.render_divisor = 2;
    const auto refused = [&] { try { GlesRenderer renderer(limits); } catch (const std::invalid_argument&) { return true; } return false; };
    check(refused(), "exact shading renders at full size only");
    limits.direct.shading = DirectShading::fast; limits.render_divisor = 3;
    check(refused(), "divisors other than 1 and 2 are refused");
    limits.render_divisor = 2;
    GlesRenderer renderer(limits); Fixture f;
    f.bp(0x20, (342u << 12) | 342u); f.bp(0x21, ((342u + 150) << 12) | (342u + 455));
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory);
    renderer.wait_until_idle();
    const Box viewport = fake::viewport, left = fake::scissor;
    f.bp(0x20, ((342u + 151) << 12) | 342u); f.bp(0x21, ((342u + 639) << 12) | (342u + 455));
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    check(viewport == Box{0, 0, 320, 228} && left == Box{0, 0, 75, 228} && fake::scissor == Box{75, 0, 245, 228},
          "draws cover half the pixels, and scissors meeting at an odd column still meet");
    f.bp(0xf1, 4u << 21); f.bp(0xe8, (1u << 10) | (342u + 320)); // Fog with a range table: 1/256 to 10/256.
    for (unsigned i = 0; i < 5; ++i) f.bp(0xe9 + i, (2 * i + 2) << 12 | (2 * i + 1));
    fake::track_uniforms = true;
    renderer.draw_direct(f.decoder.state(), f.command(), f.memory); renderer.wait_until_idle();
    const auto uniform = [](const char* name) { return fake::uniform_locations.at({fake::current_program, name}); };
    const auto table = uniform("uGxFogTable[0]");
    check(fake::uniform_values[uniform("uGxFogCenter")][0] == 160 && fake::uniform_values[table][0] == 2 / 256.0 &&
          fake::uniform_values[table + 4][0] == 10 / 256.0 && fake::uniform_values[table + 5][0] == 10 / 256.0,
          "the fog range table spans the same part of the screen");
    fake::track_uniforms = false;
    EfbClear clear; clear.rectangle = {8, 9, 101, 50}; clear.color_write = true;
    renderer.clear_efb(clear);
    TextureCopy copy; copy.x = 16; copy.y = 8; copy.width = 64; copy.height = 32; copy.format = 6; copy.stride = 1024;
    alignas(32) std::array<std::uint8_t, 8192> bytes{};
    renderer.copy_texture_resident(copy, bytes.data(), bytes.size(), 0x8000); renderer.wait_until_idle();
    check(fake::blit_rect == Box{8, 208, 40, 224}, "colour copies blit the rendered pixels");
    copy.depth = true;
    renderer.copy_texture_resident(copy, bytes.data(), bytes.size(), 0x8000); renderer.wait_until_idle();
    check(fake::viewport == Box{0, 0, 64, 32}, "a copied texture keeps its size");
    check(std::any_of(fake::shader_sources.begin(), fake::shader_sources.end(),
                      [](const std::string& s) { return s.find("texelFetch(image,(pixel)/2,lod)") != std::string::npos; }),
          "shaders that fetch EFB texels address them by EFB pixel");
    renderer.present(640, 480);
    check(fake::clear_scissor == Box{4, 4, 50, 25}, "clears round their edges as draws do");
    check(fake::blit_rect == Box{0, 0, 320, 228}, "presentation scales up the rendered pixels");
    const int depth = renderer.request_depth_readback();
    check(depth >= 0 && fake::pack_required == 320u * 228 * 4, "depth readbacks take the rendered pixels");
    fake::map_pattern = true;
    renderer.wait_depth_readback(depth);
    std::uint32_t value = 0;
    const auto at = ((227 - 7 / 2) * 320 + 13 / 2) * 4;
    check(renderer.depth_readback_value(depth, 13, 7, value) &&
          value == std::uint32_t(at % 251 << 16 | (at + 1) % 251 << 8 | (at + 2) % 251), "depth readbacks answer EFB pixels");
    fake::read_pattern_row = 320;
    check(renderer.peek_color(13, 7) == std::uint32_t((at + 3) % 251 << 24 | at % 251 << 16 | (at + 1) % 251 << 8 | (at + 2) % 251),
          "peeks read the rendered pixel an EFB pixel lies in");
    fake::map_pattern = false; fake::read_pattern_row = 0;
    const int snapshot = renderer.snapshot_efb_exact({0, 0, 640, 456});
    check(snapshot >= 0 && fake::pack_required == 640u * 228 * 4, "exact snapshots hold every rendered pixel");
    renderer.release_snapshots();
}
// A depth copy of part of the EFB packs and reads only the rendered pixels under it.
void partial_depth_reads() {
    for (const int divisor : {1, 2}) {
        GlesLimits limits; limits.render_divisor = divisor; limits.direct.shading = DirectShading::fast;
        GlesRenderer renderer(limits);
        TextureCopy copy; copy.x = 17; copy.y = 9; copy.width = 14; copy.height = 6; copy.format = 6; copy.stride = 256; copy.depth = true;
        const int bottom = 456 - copy.y - copy.height;
        const int left = copy.x / divisor, low = bottom / divisor;
        const int columns = (copy.x + copy.width - 1) / divisor - left + 1, rows = (bottom + copy.height - 1) / divisor - low + 1;
        alignas(32) std::array<std::uint8_t, 1024> bytes{}, expected{};
        fake::map_pattern = true; fake::read_pattern_row = columns;
        renderer.copy_texture(copy, bytes.data(), bytes.size());
        fake::map_pattern = false; fake::read_pattern_row = 0;
        check(fake::viewport == std::array<GLint, 4>{0, 0, columns, rows} &&
              fake::last_ivec4 == std::array<GLint, 4>{left, low, 1, columns} && fake::pack_required == std::size_t(columns) * rows * 4,
              "partial depth reads pack only the rendered pixels under them");
        std::vector<std::uint8_t> pixels(std::size_t(copy.width) * copy.height * 4);
        for (int row = 0; row < copy.height; ++row) for (int column = 0; column < copy.width; ++column) for (int k = 0; k < 4; ++k)
            pixels[(std::size_t(row) * copy.width + column) * 4 + k] = std::uint8_t(
                ((((bottom + row) / divisor - low) * columns + (copy.x + column) / divisor - left) * 4 + k) % 251);
        encode_texture_copy(copy, {pixels.data(), pixels.size()}, expected.data(), expected.size());
        check(bytes == expected, "partial depth reads return the rendered pixel each EFB pixel lies in");
    }
}
// Exact snapshots (EFB peeks outside draw-sync callbacks) are full resolution where draw-sync
// snapshots are quarter resolution, never share a slot with those, and a slot reused at the
// other resolution reads back at its new one.
void exact_snapshots() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    const int quarter = renderer.snapshot_efb();
    check(quarter >= 0 && fake::pack_required == 320 * 114 * 4, "draw-sync snapshots stay quarter resolution");
    const int exact = renderer.snapshot_efb_exact(EfbRegion{});
    check(exact >= 0 && exact != quarter && fake::pack_required == 1280 * 456 * 4,
          "an exact snapshot of the same EFB reads back every pixel in a slot of its own");
    check(renderer.snapshot_efb_exact(EfbRegion{}) == exact, "exact snapshots of an unchanged EFB share their slot");
    fake::map_pattern = true;
    const auto full = [](int x, int y) {
        const auto at = std::uint32_t(((455 - y) * 1280 + 640 + x) * 4);
        const auto byte = [&](std::uint32_t k) { return std::uint32_t((at + k) % 251); };
        return byte(3) << 24 | byte(0) << 16 | byte(1) << 8 | byte(2);
    };
    std::uint32_t a = 0, b = 0;
    renderer.wait_snapshot(exact);
    check(renderer.peek_color_snapshot(exact, 13, 7, a) && renderer.peek_color_snapshot(exact, 14, 7, b) && a == full(13, 7) &&
          b == full(14, 7) && a != b, "exact snapshot peeks answer each pixel");
    renderer.release_snapshots();
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    const int reused = renderer.snapshot_efb_exact(EfbRegion{});
    check(reused == quarter && fake::pack_required == 1280 * 456 * 4, "a quarter-resolution slot is reused at full resolution");
    renderer.wait_snapshot(reused);
    check(renderer.peek_color_snapshot(reused, 13, 7, a) && a == full(13, 7), "and answers at full resolution");
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    const int back = renderer.snapshot_efb();
    check(back == exact && fake::pack_required == 320 * 114 * 4, "and a full-resolution slot at quarter resolution");
    fake::map_pattern = false;
    renderer.release_snapshots();
}
// Panfrost reads back through compute passes into buffers, at the offsets glReadPixels uses.
void panfrost_readback() {
    const char* name = fake::renderer_name;
    fake::renderer_name = "Mali-G31 (Panfrost)";
    {
        GlesLimits limits; limits.direct.shading = DirectShading::fast; limits.direct.snapshot_scale = 1;
        GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
        renderer.draw_direct(f.decoder.state(), command, f.memory);
        auto reads = fake::read_pixels, dispatches = fake::dispatches;
        const int index = renderer.snapshot_efb(EfbRegion{100, 200, 16, 8});
        check(index >= 0 && fake::read_pixels == reads && fake::dispatches == dispatches + 2 &&
              fake::pack_required == ((455 - 200) * 1280 + 640 + 100 + 15) * 4 + 4,
              "a region snapshot is stored by two compute passes, one per block");
        renderer.wait_snapshot(index);
        check(renderer.snapshot_ready(index) && fake::read_pixels == reads, "its readback is collected without glReadPixels");
        renderer.release_snapshots();
    }
    {
        GlesRenderer renderer; Fixture f; f.memory.bytes.resize(64,0xa5);
        renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
        TextureCopy p; p.width=8; p.height=4; p.format=1; p.luminance=true; p.stride=32;
        alignas(32) std::array<std::uint8_t,64> bytes{};
        renderer.copy_texture_resident(p,bytes.data(),bytes.size(),0x8000);
        f.bp(0x8b,0x400c07);
        const auto reads=fake::read_pixels, dispatches=fake::dispatches;
        renderer.draw_direct(f.decoder.state(),f.command(),f.memory); renderer.wait_until_idle();
        check(renderer.stats().direct.materialized==1 && fake::read_pixels==reads && fake::dispatches==dispatches+1 &&
              fake::pack_required==8*4*4, "a materialized copy is stored by one compute pass");
    }
    fake::renderer_name = name;
}
// A snapshot whose fence signals after its readback task ran is published by the idle GL thread,
// with no later GL work; wait_snapshot waits for that publication rather than for queued work.
void idle_snapshot_publication() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast; limits.direct.snapshot_scale = 1;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    renderer.start_submission([] {}, [] {}, [] {});
    const auto until = [](const std::function<bool()>& done) {
        for (int i = 0; i < 500 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return done();
    };
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    fake::wait_result = GL_TIMEOUT_EXPIRED;
    const int first = renderer.snapshot_efb();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(first >= 0 && !renderer.snapshot_ready(first), "a snapshot whose fence has not signalled is not read back");
    fake::wait_result = GL_ALREADY_SIGNALED;
    check(until([&] { return renderer.snapshot_ready(first); }), "the idle GL thread publishes it once the fence signals");
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    fake::wait_result = GL_TIMEOUT_EXPIRED;
    const int second = renderer.snapshot_efb();
    std::thread signal([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        fake::wait_result = GL_ALREADY_SIGNALED;
    });
    renderer.wait_snapshot(second);
    signal.join();
    check(second >= 0 && renderer.snapshot_ready(second), "wait_snapshot returns once the readback is published");
    renderer.stop_submission();
    renderer.release_snapshots();
}
void region_snapshots() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast; limits.direct.snapshot_scale = 1;
    GlesRenderer renderer(limits); Fixture f; const auto command = f.command();
    renderer.draw_direct(f.decoder.state(), command, f.memory);
    const EfbRegion region{100, 200, 16, 8};
    const int index = renderer.snapshot_efb(region);
    check(index >= 0 && fake::pack_required == ((455 - 200) * 1280 + 640 + 100 + 15) * 4 + 4,
          "a region snapshot transfers only the region's rows and columns");
    fake::map_pattern = true; fake::read_pattern_row = 1280;
    // What a whole snapshot answers (full_resolution_snapshots): bottom-up rows of 640
    // depth then 640 colour texels.
    const auto whole = [](int x, int y) {
        const auto at = std::uint32_t(((455 - y) * 1280 + 640 + x) * 4);
        const auto byte = [&](std::uint32_t k) { return std::uint32_t((at + k) % 251); };
        return byte(3) << 24 | byte(0) << 16 | byte(1) << 8 | byte(2);
    };
    const auto reads = fake::read_pixels;
    const auto misses = renderer.stats().region_misses;
    renderer.wait_snapshot(index);
    check(renderer.snapshot_ready(index) && fake::read_pixels == reads && renderer.stats().region_misses == misses,
          "waiting for a snapshot collects its readback without reading a pixel");
    const int second = renderer.snapshot_efb(EfbRegion{300, 100, 4, 4});
    renderer.select_snapshot(second);
    check(renderer.peek_color(3, 455) == whole(3, 455) && renderer.snapshot_ready(second),
          "a first peek outside the region still collects the region's readback");
    renderer.release_snapshot(second);
    renderer.select_snapshot(index);
    check(renderer.peek_color(107, 203) == whole(107, 203) && renderer.peek_color(115, 207) == whole(115, 207) &&
          renderer.stats().region_misses == misses + 1,
          "peeks inside the region read the readback, as a whole snapshot would");
    std::uint32_t inside = 0, outside = 0;
    check(renderer.peek_color_snapshot(index, 100, 200, inside) && inside == whole(100, 200),
          "the any-thread peek answers inside the region");
    check(!renderer.peek_color_snapshot(index, 116, 203, outside) && !renderer.peek_color_snapshot(index, 107, 208, outside),
          "the any-thread peek declines outside the region");
    check(renderer.peek_color(140, 230) == whole(140, 230) && renderer.peek_color(3, 455) == whole(3, 455) &&
          renderer.peek_color(116, 199) == whole(116, 199) && renderer.stats().region_misses == misses + 4,
          "a peek outside the region reads the retained snapshot exactly");
    fake::map_pattern = false; fake::read_pattern_row = 0;
    renderer.release_snapshots();
}
void host_bloom() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits);
    bool rejected = false;
    try { renderer.end_bloom({}); } catch (const std::logic_error&) { rejected = true; }
    check(rejected, "bloom end requires a begin");
    const auto attached = fake::color_attachments;
    const auto clears = fake::clears, draws = fake::draws;
    renderer.begin_bloom();
    rejected = false;
    try { renderer.begin_bloom(); } catch (const std::logic_error&) { rejected = true; }
    check(rejected, "blooms do not nest");
    bool swapped = false;
    for (const auto& [framebuffer, texture] : attached) {
        if (!texture) continue;
        const auto now = fake::color_attachments[framebuffer];
        if (now != texture) swapped = true;
    }
    check(swapped && fake::clears == clears + 1 && fake::draws == draws, "bloom begin swaps in a cleared colour without drawing");
    EfbBloom bloom; bloom.intensity = 128; bloom.level1_weight = 42; bloom.level2_weight = 21;
    renderer.end_bloom(bloom);
    for (const auto& [framebuffer, texture] : attached)
        check(fake::color_attachments[framebuffer] == texture, "bloom end restores the scene colour");
    check(fake::draws == draws + 4 && renderer.stats().blooms == 1, "bloom draws three levels and one additive pass");
}
void fill_by_alpha() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    const EfbAlphaFill fill{{0, 0, 0, 128}, 1};
    const auto refuses = [&](GlesRenderer& renderer) {
        try { renderer.fill_by_alpha(fill); } catch (const std::logic_error&) { return !renderer.fills_by_alpha(); }
        return false;
    };
    { GlesRenderer renderer(limits); check(refuses(renderer), "a fill by alpha needs framebuffer fetch"); }
    for (const char* extension : {"GL_ARM_shader_framebuffer_fetch", "GL_EXT_shader_framebuffer_fetch"}) {
        const auto extensions = std::exchange(fake::extensions, {extension});
        { GlesRenderer renderer; check(refuses(renderer), "a fill by alpha needs fast shading"); }
        GLuint program = 0;
        {
            GlesRenderer renderer(limits);
            const auto attached = fake::color_attachments;
            const auto draws = fake::draws, copies = fake::texture_copies, blits = fake::blits;
            fake::shader_sources.clear();
            renderer.fill_by_alpha(fill); renderer.fill_by_alpha(fill);
            program = fake::current_program;
            const bool named = std::any_of(fake::shader_sources.begin(), fake::shader_sources.end(),
                                           [&](const std::string& s) { return s.find(extension) != std::string::npos; });
            check(renderer.fills_by_alpha() && named && fake::draws == draws + 2 && fake::texture_copies == copies &&
                  fake::blits == blits && fake::color_attachments == attached, "a fill by alpha draws over the EFB without copying it");
        }
        check(program && fake::deleted_programs.count(program), "destroying a renderer releases its alpha fill program");
        fake::extensions = extensions;
    }
}
void offscreen_pass() {
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits);
    bool rejected = false;
    try { renderer.end_offscreen(); } catch (const std::logic_error&) { rejected = true; }
    check(rejected, "offscreen end requires a begin");
    const auto colors = fake::color_attachments;
    const auto depths = fake::depth_attachments;
    const auto clears = fake::clears;
    renderer.begin_offscreen();
    rejected = false;
    try { renderer.begin_offscreen(); } catch (const std::logic_error&) { rejected = true; }
    check(rejected, "offscreen passes do not nest");
    rejected = false;
    try { renderer.begin_bloom(); } catch (const std::logic_error&) { rejected = true; }
    check(rejected, "native bloom does not start inside an offscreen pass");
    bool color_swapped = false, depth_swapped = false;
    for (const auto& [framebuffer, texture] : colors) if (texture && fake::color_attachments[framebuffer] != texture) color_swapped = true;
    for (const auto& [framebuffer, texture] : depths) if (texture && fake::depth_attachments[framebuffer] != texture) depth_swapped = true;
    check(color_swapped && depth_swapped && fake::clears == clears + 1, "offscreen begin attaches a cleared colour and depth");
    renderer.end_offscreen();
    for (const auto& [framebuffer, texture] : colors) check(fake::color_attachments[framebuffer] == texture, "offscreen end restores the EFB colour");
    for (const auto& [framebuffer, texture] : depths) check(fake::depth_attachments[framebuffer] == texture, "offscreen end restores the EFB depth");
}
void direct_geometry_cache() {
    struct Indexed : test::Memory {
        std::vector<std::uint8_t> positions;
        MemoryArrayView array_view(std::uint32_t address) override {
            if (address != 0x9000) return {};
            return {{positions.data(), positions.size()}, 0};
        }
    };
    Fixture f; Indexed memory; memory.bytes = f.memory.bytes;
    for (unsigned i = 0; i < 8; ++i) for (float c : {100.0f + 25 * i, 100.0f + 10 * i, -0.5f}) append_float(memory.positions, c);
    f.cp(0x50, (2u << 9) | (1u << 13)); f.cp(0xa0, 0x9000); f.cp(0xb0, 12);
    std::vector<std::uint8_t> fifo;
    for (unsigned i = 0; i < 8; ++i) {
        fifo.push_back(static_cast<std::uint8_t>(i));
        fifo.insert(fifo.end(), {255, 32, 64, 255});
        append_float(fifo, .25f); append_float(fifo, .75f); append_float(fifo, i & 1 ? 1 : 0); append_float(fifo, i & 2 ? 1 : 0);
    }
    Draw draw; draw.primitive = 0x80; draw.vertex_count = 8;
    std::string error; check(f.decoder.state().vertex_layout(0, draw.layout, error), error.c_str());
    draw.vertices = {fifo.data(), fifo.size()};
    GlesRenderer renderer;
    // The payload has no source, as vertices a port writes itself: it is cached once its
    // content shows up again.
    renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.geometry_misses == 0 && s.geometries == 0 && s.vertex_bytes > 0, "sourceless geometry streams when first seen");
    const auto streamed = s.vertex_bytes;
    renderer.draw_direct(f.decoder.state(), draw, memory);
    renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.geometry_misses == 1 && s.geometry_hits == 1 && s.geometries == 1, "unchanged indexed geometry is reused");
    check(s.vertex_bytes == streamed, "cached geometry draws from resident buffers without streaming");
    memory.positions[0] ^= 1;
    renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.geometry_misses == 2 && s.geometry_hits == 1, "a changed consumed array span forces reconversion");
    fifo[0] = 1;
    renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.geometry_misses == 2 && s.geometry_hits == 1 && s.vertex_bytes > streamed, "changed FIFO bytes never hit and stream first");
    // Content that differs every frame, such as animated vertices, is never cached.
    const auto original = fifo[5];
    for (unsigned frame = 0; frame < 4; ++frame) {
        renderer.end_frame();
        fifo[5] = static_cast<std::uint8_t>(frame);
        renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    }
    s = renderer.stats().direct;
    check(s.geometry_misses == 2 && s.geometry_hits == 1, "sourceless content that changes every frame is streamed");
    fifo[5] = original;
    // Enough settled entries to be packed into an arena at a frame boundary.
    std::vector<std::vector<std::uint8_t>> variants;
    for (unsigned v = 0; v < 70; ++v) { variants.push_back(fifo); append_float(variants.back(), 0); std::memcpy(variants.back().data() + 5, &v, 4); variants.back().pop_back(); variants.back().pop_back(); variants.back().pop_back(); variants.back().pop_back(); }
    auto draw_all = [&] {
        for (auto& bytes : variants) { Draw d = draw; d.vertices = {bytes.data(), bytes.size()}; renderer.draw_direct(f.decoder.state(), d, memory); }
        renderer.wait_until_idle();
    };
    draw_all();
    renderer.end_frame();
    draw_all();
    const auto misses = renderer.stats().direct.geometry_misses, hits = renderer.stats().direct.geometry_hits;
    check(misses == 72, "repeated sourceless variants are cached");
    const auto loose_draws = fake::draws;
    draw_all();
    const auto drawn = fake::draws - loose_draws;
    const auto each = fake::submitted_index_count;
    renderer.present(640, 480); renderer.present(640, 480);
    const auto packed_draws = fake::draws;
    draw_all();
    s = renderer.stats().direct;
    check(s.geometry_misses == misses && s.geometry_hits == hits + 140, "packed geometry keeps hitting after an arena move");
    check(drawn == 70 && fake::draws - packed_draws == 1 && fake::submitted_index_count == 70 * each,
          "equal-state draws of meshes packed together become one draw");
}
// Resident draws of one geometry that change only their position matrix become one
// instanced draw whose per-instance rows are each draw's own matrix, bit for bit.
void direct_instancing() {
    struct Indexed : test::Memory {
        std::vector<std::uint8_t> positions;
        MemoryArrayView array_view(std::uint32_t address) override {
            if (address != 0x9000) return {};
            return {{positions.data(), positions.size()}, 0};
        }
        // A display-list payload: resident from its first draw.
        SourceIdentity source_identity(const void* bytes, std::size_t) override { return {bytes, 1}; }
    };
    Fixture f; Indexed memory; memory.bytes = f.memory.bytes;
    for (unsigned i = 0; i < 8; ++i) for (float c : {100.0f + 25 * i, 100.0f + 10 * i, -0.5f}) append_float(memory.positions, c);
    f.cp(0x50, (2u << 9) | (1u << 13)); f.cp(0xa0, 0x9000); f.cp(0xb0, 12);
    // More vertices than draws that are batched instead take.
    std::vector<std::uint8_t> fifo;
    for (unsigned i = 0; i < 68; ++i) {
        fifo.push_back(static_cast<std::uint8_t>(i % 8));
        fifo.insert(fifo.end(), {255, 32, 64, 255});
        append_float(fifo, .25f); append_float(fifo, .75f); append_float(fifo, i & 1 ? 1 : 0); append_float(fifo, i & 2 ? 1 : 0);
    }
    Draw draw; draw.primitive = 0x80; draw.vertex_count = 68;
    std::string error; check(f.decoder.state().vertex_layout(0, draw.layout, error), error.c_str());
    draw.vertices = {fifo.data(), fifo.size()};
    GlesLimits limits; limits.direct.shading = DirectShading::fast;
    GlesRenderer renderer(limits);
    const float shifts[] = {0.0f, 12.5f, -40.25f};
    const auto draws = fake::draws, instanced = fake::instanced_draws;
    for (float shift : shifts) { f.f(3, shift); renderer.draw_direct(f.decoder.state(), draw, memory); }
    renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.draws == 3 && s.instanced_draws == 2 && s.submissions == 1 && s.uniform_blocks == 1,
          "matrix-only changes on resident geometry join one instanced draw with one shared block");
    check(fake::draws == draws + 1 && fake::instanced_draws == instanced + 1 && fake::instance_count == 3,
          "one instanced driver draw of three instances");
    check(fake::instance_size == 3 * 6 * 16 && std::size_t(fake::instance_offset) + std::size_t(fake::instance_size) <= fake::uniform_bytes.size(),
          "the instance rows are bound at binding 1");
    bool rows = true;
    for (unsigned i = 0; i < 3; ++i) {
        float row[12];
        std::memcpy(row, fake::uniform_bytes.data() + fake::instance_offset + i * 96, sizeof row);
        rows = rows && row[0] == 1 && row[1] == 0 && row[2] == 0 && row[3] == shifts[i] && row[5] == 1 && row[10] == 1;
    }
    check(rows, "each instance carries its own position matrix rows");
    check(std::any_of(fake::shader_sources.begin(), fake::shader_sources.end(),
                      [](const std::string& v) { return v.find("u_instance[ib]") != std::string::npos; }),
          "the instanced variant reads the position matrix per instance");
    // Rewriting unchanged state between draws keeps the run.
    renderer.present(640, 480);
    const auto before = renderer.stats().direct;
    for (float shift : shifts) { f.bp(0x41, 0xf4a9); f.f(3, shift); renderer.draw_direct(f.decoder.state(), draw, memory); }
    renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.instanced_draws == before.instanced_draws + 2 && s.submissions == before.submissions + 1,
          "identical state written again still joins the instance run");
    // A texture or state change, or a different geometry, starts a separate draw.
    f.f(3, 7.0f); renderer.draw_direct(f.decoder.state(), draw, memory);
    f.bp(0x41, 0xf118); f.f(3, 8.0f); renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.draws == before.draws + 5 && s.instanced_draws == before.instanced_draws + 2 && s.submissions == before.submissions + 3,
          "a state change ends the instance run");
    // An evicted instanced variant is planned again, not reused.
    GlesLimits small = limits; small.direct.programs = 2;
    GlesRenderer evicting(small);
    f.bp(0x41, 0xf4a9);
    auto instance_pair = [&] {
        for (float shift : {1.0f, 2.0f}) { f.f(3, shift); evicting.draw_direct(f.decoder.state(), draw, memory); }
        evicting.wait_until_idle(); evicting.present(640, 480);
    };
    instance_pair();
    // The base program is used again alone, then a third program evicts the variant.
    f.f(3, 5.0f); evicting.draw_direct(f.decoder.state(), draw, memory); evicting.wait_until_idle(); evicting.present(640, 480);
    const auto first = evicting.stats().direct;
    f.bp(0xc0, 0x8f8a0); evicting.draw_direct(f.decoder.state(), draw, memory); evicting.wait_until_idle(); evicting.present(640, 480);
    f.bp(0xc0, 0x8f8af);
    instance_pair();
    const auto again = evicting.stats().direct;
    check(again.instanced_draws == first.instanced_draws + 1 && again.program_misses == first.program_misses + 2,
          "an evicted instanced variant is planned again");
}
// A reader that reports write generations per byte range lets unchanged spans skip the
// byte comparison; a new generation makes the next draw compare and reconvert.
void direct_range_generations() {
    struct Tracked : test::Memory {
        std::vector<std::uint8_t> positions;
        std::uint64_t generation = 1;
        MemoryArrayView array_view(std::uint32_t address) override {
            if (address != 0x9000) return {};
            return {{positions.data(), positions.size()}, 0};
        }
        std::uint64_t range_generation(const MemoryArrayView&, std::uint32_t address, std::size_t size) override {
            return address >= 0x9000 && address + size <= 0x9000 + positions.size() ? generation : 0;
        }
        // A display-list payload: resident from its first draw.
        SourceIdentity source_identity(const void* bytes, std::size_t) override { return {bytes, 1}; }
    };
    Fixture f; Tracked memory; memory.bytes = f.memory.bytes;
    for (unsigned i = 0; i < 8; ++i) for (float c : {100.0f + 25 * i, 100.0f + 10 * i, -0.5f}) append_float(memory.positions, c);
    f.cp(0x50, (2u << 9) | (1u << 13)); f.cp(0xa0, 0x9000); f.cp(0xb0, 12);
    std::vector<std::uint8_t> fifo;
    for (unsigned i = 0; i < 8; ++i) {
        fifo.push_back(static_cast<std::uint8_t>(i));
        fifo.insert(fifo.end(), {255, 32, 64, 255});
        append_float(fifo, .25f); append_float(fifo, .75f); append_float(fifo, i & 1 ? 1 : 0); append_float(fifo, i & 2 ? 1 : 0);
    }
    Draw draw; draw.primitive = 0x80; draw.vertex_count = 8;
    std::string error; check(f.decoder.state().vertex_layout(0, draw.layout, error), error.c_str());
    draw.vertices = {fifo.data(), fifo.size()};
    GlesRenderer renderer;
    renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    const auto validated = renderer.stats().direct.geometry_validated_bytes;
    for (unsigned frame = 0; frame < 8; ++frame) {
        renderer.present(640, 480);
        renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    }
    auto s = renderer.stats().direct;
    check(s.geometry_misses == 1 && s.geometry_hits == 8, "geometry with unchanged range generations is reused");
    // At most one periodic full comparison in eight frames.
    check(s.geometry_validated_bytes - validated <= memory.positions.size(), "unchanged range generations skip comparing bytes");
    memory.positions[0] ^= 1; ++memory.generation;
    renderer.present(640, 480);
    renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    check(renderer.stats().direct.geometry_misses == 2, "a new range generation with changed bytes reconverts");
    ++memory.generation;
    renderer.present(640, 480);
    renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle();
    s = renderer.stats().direct;
    check(s.geometry_misses == 2 && s.geometry_hits == 9, "a new range generation with the same bytes compares and hits");
}
// A reader that names a write epoch lets a resident geometry skip its span checks while the epoch
// holds; a vertex array rewritten in place must still be seen on the next draw once it advances.
void direct_write_epoch() {
    struct Epoch : test::Memory {
        std::vector<std::uint8_t> positions;
        std::uint64_t generation = 1, epoch = 1, generation_calls = 0;
        MemoryArrayView array_view(std::uint32_t address) override {
            if (address != 0x9000) return {};
            return {{positions.data(), positions.size()}, 0};
        }
        std::uint64_t range_generation(const MemoryArrayView&, std::uint32_t address, std::size_t size) override {
            ++generation_calls;
            return address >= 0x9000 && address + size <= 0x9000 + positions.size() ? generation : 0;
        }
        std::uint64_t write_epoch() override { return epoch; }
    };
    Fixture f; Epoch memory; memory.bytes = f.memory.bytes;
    for (unsigned i = 0; i < 8; ++i) for (float c : {100.0f + 25 * i, 100.0f + 10 * i, -0.5f}) append_float(memory.positions, c);
    f.cp(0x50, (2u << 9) | (1u << 13)); f.cp(0xa0, 0x9000); f.cp(0xb0, 12);
    std::vector<std::uint8_t> fifo;
    for (unsigned i = 0; i < 8; ++i) {
        fifo.push_back(static_cast<std::uint8_t>(i));
        fifo.insert(fifo.end(), {255, 32, 64, 255});
        append_float(fifo, .25f); append_float(fifo, .75f); append_float(fifo, i & 1 ? 1 : 0); append_float(fifo, i & 2 ? 1 : 0);
    }
    Draw draw; draw.primitive = 0x80; draw.vertex_count = 8;
    std::string error; check(f.decoder.state().vertex_layout(0, draw.layout, error), error.c_str());
    draw.vertices = {fifo.data(), fifo.size()};
    GlesRenderer renderer;
    auto draw_frame = [&] { renderer.present(640, 480); renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle(); };
    // The first frame streams the sourceless vertices, the second caches them.
    draw_frame(); draw_frame(); draw_frame();
    memory.generation_calls = 0;
    for (unsigned i = 0; i < 4; ++i) { renderer.draw_direct(f.decoder.state(), draw, memory); }
    renderer.wait_until_idle();
    auto s = renderer.stats().direct;
    check(s.geometry_misses == 1 && s.geometry_hits == 5, "resident geometry keeps hitting while the write epoch holds");
    check(memory.generation_calls == 0, "an unchanged write epoch skips the span checks of later draws");
    memory.positions[0] ^= 1; ++memory.generation; ++memory.epoch;
    draw_frame();
    s = renderer.stats().direct;
    check(s.geometry_misses == 2, "a vertex array rewritten in place is seen once the write epoch advances");
    ++memory.epoch;
    memory.generation_calls = 0;
    draw_frame();
    check(memory.generation_calls > 0 && renderer.stats().direct.geometry_hits == s.geometry_hits + 1,
          "an advanced write epoch revalidates the spans");
    memory.epoch = 0;
    memory.generation_calls = 0;
    draw_frame(); draw_frame();
    check(memory.generation_calls >= 2, "a reader without an epoch is checked on every draw");
    memory.positions[4] ^= 1; ++memory.generation;
    draw_frame();
    check(renderer.stats().direct.geometry_misses == 3, "a reader without an epoch sees a rewritten array");
    fifo[0] = 1; ++memory.epoch;
    const auto hits = renderer.stats().direct.geometry_hits;
    draw_frame();
    check(renderer.stats().direct.geometry_hits == hits, "a rewritten FIFO payload never hits a resident entry");
}
// A display list rewritten in place under the same pointer: a reported write is seen at once, an
// unreported one by the comparison each entry makes once every 64 frames.
void direct_rewritten_list() {
    struct Listed : test::Memory {
        std::vector<std::uint8_t> arrays;
        std::uint64_t generation = 1;
        MemoryArrayView array_view(std::uint32_t address) override {
            if (address != 0x9000) return {};
            return {{arrays.data(), arrays.size()}, 0};
        }
        SourceIdentity source_identity(const void* data, std::size_t) override { return {data, generation}; }
    };
    Fixture f; Listed memory; memory.bytes = f.memory.bytes;
    for (unsigned i = 0; i < 8; ++i) for (float c : {100.0f + 25 * i, 100.0f + 10 * i, -0.5f}) append_float(memory.arrays, c);
    f.cp(0x50, (2u << 9) | (1u << 13)); f.cp(0xa0, 0x9000); f.cp(0xb0, 12);
    std::vector<std::uint8_t> fifo;
    for (unsigned i = 0; i < 8; ++i) {
        fifo.push_back(static_cast<std::uint8_t>(i));
        fifo.insert(fifo.end(), {255, 32, 64, 255});
        append_float(fifo, .25f); append_float(fifo, .75f); append_float(fifo, i & 1 ? 1 : 0); append_float(fifo, i & 2 ? 1 : 0);
    }
    Draw draw; draw.primitive = 0x80; draw.vertex_count = 8;
    std::string error; check(f.decoder.state().vertex_layout(0, draw.layout, error), error.c_str());
    draw.vertices = {fifo.data(), fifo.size()};
    GlesRenderer renderer;
    auto draw_frame = [&] { renderer.present(640, 480); renderer.draw_direct(f.decoder.state(), draw, memory); renderer.wait_until_idle(); };
    for (unsigned i = 0; i < 4; ++i) draw_frame();
    check(renderer.stats().direct.geometry_misses == 1 && renderer.stats().direct.geometry_hits == 3, "an unchanged list is named by its source");
    fifo[1] = 128; ++memory.generation;
    draw_frame();
    check(renderer.stats().direct.geometry_misses == 2, "a list rewritten in place with a reported write draws its new bytes");
    fifo[1] = 64;
    const auto misses = renderer.stats().direct.geometry_misses;
    bool seen = false;
    for (unsigned i = 0; i < 64 && !seen; ++i) { draw_frame(); seen = renderer.stats().direct.geometry_misses > misses; }
    check(seen, "a list rewritten without a report is found by the periodic comparison");
}
// Display-list payloads named by their source: one list drawn from several vertex arrays
// keeps an entry per array, and a list whose arrays move every frame is streamed.
void direct_source_geometry() {
    struct Sourced : test::Memory {
        std::vector<std::uint8_t> arrays;
        MemoryArrayView array_view(std::uint32_t address) override {
            if (address < 0x9000 || address >= 0x9000 + arrays.size()) return {};
            return {{arrays.data() + (address - 0x9000), arrays.size() - (address - 0x9000)}, 0};
        }
        SourceIdentity source_identity(const void* data, std::size_t) override { return {data, 1}; }
    };
    Fixture f; Sourced memory; memory.bytes = f.memory.bytes;
    for (unsigned block = 0; block < 64; ++block)
        for (unsigned i = 0; i < 8; ++i) {
            for (float c : {100.0f + 25 * i + block, 100.0f + 10 * i, -0.5f}) append_float(memory.arrays, c);
            if (i == 7) memory.arrays.resize((block + 1) * 0x100u);
        }
    f.cp(0x50, (2u << 9) | (1u << 13)); f.cp(0xb0, 12);
    auto list = [](std::uint8_t tag) {
        std::vector<std::uint8_t> fifo;
        for (unsigned i = 0; i < 8; ++i) {
            fifo.push_back(static_cast<std::uint8_t>(i));
            fifo.insert(fifo.end(), {255, 32, 64, tag});
            append_float(fifo, .25f); append_float(fifo, .75f); append_float(fifo, i & 1 ? 1 : 0); append_float(fifo, i & 2 ? 1 : 0);
        }
        return fifo;
    };
    const auto shared = list(255), moving = list(254), skinned = list(253);
    Draw draw; draw.primitive = 0x80; draw.vertex_count = 8;
    std::string error; check(f.decoder.state().vertex_layout(0, draw.layout, error), error.c_str());
    GlesRenderer renderer;
    auto draw_at = [&](const std::vector<std::uint8_t>& fifo, std::uint32_t base) {
        f.cp(0xa0, base);
        Draw d = draw; d.vertices = {fifo.data(), fifo.size()};
        renderer.draw_direct(f.decoder.state(), d, memory);
    };
    for (unsigned frame = 0; frame < 4; ++frame) {
        for (unsigned instance = 0; instance < 3; ++instance) draw_at(shared, 0x9000 + instance * 0x100);
        renderer.wait_until_idle(); renderer.present(640, 480);
    }
    auto s = renderer.stats().direct;
    check(s.geometry_misses == 3 && s.geometry_hits == 9, "one list drawn from three arrays keeps an entry for each");
    for (unsigned frame = 0; frame < 6; ++frame) {
        draw_at(moving, 0x9400 + frame * 0x100);
        renderer.wait_until_idle(); renderer.present(640, 480);
    }
    const auto streamed = renderer.stats().direct;
    check(streamed.geometry_misses == s.geometry_misses + 3 && streamed.draws == s.draws + 6 &&
          streamed.vertex_bytes > s.vertex_bytes, "a list whose arrays move every frame streams after two unreused entries");
    for (unsigned frame = 0; frame < 64; ++frame) renderer.present(640, 480);
    draw_at(moving, 0x9000 + 40 * 0x100); renderer.wait_until_idle();
    check(renderer.stats().direct.geometry_misses == streamed.geometry_misses + 1, "a streamed source is cached again after 64 frames");
    draw_at(shared, 0x9000); renderer.wait_until_idle();
    check(renderer.stats().direct.geometry_hits == streamed.geometry_hits + 1, "other sources keep hitting");
    const auto skin = [&](unsigned pose) {
        for (unsigned pass = 0; pass < 2; ++pass) draw_at(skinned, 0x9000 + pose % 64 * 0x100);
        renderer.wait_until_idle(); renderer.present(640, 480);
    };
    auto misses = renderer.stats().direct.geometry_misses;
    for (unsigned frame = 0; frame < 24; ++frame) skin(frame / 2);
    check(renderer.stats().direct.geometry_misses == misses + 3, "a list drawn in two passes whose arrays move every other frame streams");
    misses = renderer.stats().direct.geometry_misses;
    for (unsigned frame = 0; frame < 256; ++frame) skin(frame);
    check(renderer.stats().direct.geometry_misses == misses + 2, "a list that keeps moving is tried again less often");
}
int main() {
    explicit_completion();
    slow_retirement_is_a_hitch();
    try {
        adjacent_draw_batches(); clip_disabled_draw_behind_eye(); batch_geometry_bound(); parallel_batch_preparation(); program_uniform_values(); program_working_set(); depth_query_transfer_bounds(); captured_texture_cache(); complete_mip_cache_budget(); resident_texture_cache();
        failed_upload_poison();
        inherited_transfer_state();
        fence_failure_and_thread_owner();
        validation_precedes_mutation();
        warm_shader_validation(); rgb8_replacement_boundary(); clear_boundary(); masked_clears(); waiting_clears(); efb_layout_boundary();
        display_copy_boundary(); repeated_presentation();
        large_texture_working_set(); direct_draw_path(); live_depth_peeks_share_a_readback(); strip_row_peeks(); split_clear_waits_per_target(); asynchronous_depth_readback();
        rejected_program_skips_draws();
        unready_program_policy();
        program_reuse_across_tev_colours();
        program_follows_lod_bias();
        constant_alpha_with_source_alpha_blend();
        resident_copies(); resident_copy_crops(); resident_copy_palettes(); resident_copy_extension(); strided_resident_copies(); composed_resident_copies(); resident_copy_chain(); dma_over_resident_copies(); stamped_resident_copies(); written_back_copies(); known_copies();
        z_texture_clear();
        direct_geometry_cache();
        direct_instancing();
        direct_range_generations();
        direct_write_epoch();
        direct_rewritten_list();
        direct_source_geometry();
    format_after_depth_copy();
    copy_clear_invalidation();
    merged_copies();
    strip_copy_runs(); strip_tiles();
        direct_batched_draws();
        direct_batched_normals();
        direct_batch_merging();
        direct_batched_materials();
        direct_uniform_blocks();
        direct_uniform_deltas();
        direct_state_plan_cache();
        direct_group_results();
        split_stream_geometry();
        large_split_stream_indices();
        shared_state_snapshots();
        wrapped_coordinates(); unread_indirect_matrices();
        unchanged_registers_keep_the_state();
        state_equality_ignores_padding();
        direct_full_matrix_block();
        direct_batched_zero_alpha();
        direct_batched_vertex_fog();
        direct_clip_culling();
        direct_guard_band_discard();
        direct_indexed_clip_culling();
        direct_submission_thread(); presentation_thread(); direct_texture_copy_readback();
        host_thread_submission(); queued_task_limit();
        host_bloom();
        fill_by_alpha();
        offscreen_pass();
        shared_depth_snapshots();
        snapshot_layout();
        full_resolution_snapshots();
        half_resolution();
        partial_depth_reads();
        exact_snapshots();
        frames_in_flight(); skipped_frames();
        region_snapshots(); panfrost_readback(); idle_snapshot_publication();
        texture_generations();
        present_mapping(); no_blits_on_the_frame_path();
        std::cout << "GLES dispatch boundary tests passed (not GPU rendering proof)\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
