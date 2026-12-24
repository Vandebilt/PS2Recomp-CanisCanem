#include "MiniTest.h"
#include <cstdlib>
#include <iostream>

void register_code_generator_tests();
void register_r5900_decoder_tests();
void register_elf_analyzer_tests();
void register_pad_input_tests();
void register_ps2_runtime_io_tests();
void register_ps2_runtime_kernel_tests();
void register_ps2_runtime_interrupt_tests();
void register_ps2_memory_tests();
void register_ps2_gfx_thread_tests();
void register_ps2_frame_rate_tests();
void register_ps2_vu1_tests();
void register_ps2_vu_tests();
void register_ps2_gs_tests();
void register_ps2_gs_gpu_tests();
void register_ps2_iop_tests();
void register_ps2_sif_rpc_tests();
void register_ps2_sif_dma_tests();
void register_ps2_recompiler_tests();
void register_ps2_runtime_expansion_tests();
void register_ps2_float_semantics_tests();
void register_ps2_ee_fast_tests();
void register_ps2_keyboard_mouse_tests();
void register_ps2_host_settings_tests();
void register_ps2_read_ahead_tests();
void register_ps2_ee_check_tests();
void register_ps2_key_bindings_tests();
void register_ps2_host_texts_tests();
void register_ps2_shader_cache_tests();
void register_ps2_audio_stream_tests();
void reset_ps2_test_function_table();

int main()
{
    MiniTest::BeforeEach(reset_ps2_test_function_table);

    register_code_generator_tests();
    register_r5900_decoder_tests();
    register_elf_analyzer_tests();
    register_pad_input_tests();
    register_ps2_runtime_io_tests();
    register_ps2_runtime_kernel_tests();
    register_ps2_runtime_interrupt_tests();
    register_ps2_memory_tests();
    register_ps2_gfx_thread_tests();
    register_ps2_frame_rate_tests();
    register_ps2_vu1_tests();
    register_ps2_vu_tests();
    register_ps2_gs_tests();
    register_ps2_gs_gpu_tests();
    register_ps2_iop_tests();
    register_ps2_sif_rpc_tests();
    register_ps2_sif_dma_tests();
    register_ps2_recompiler_tests();
    register_ps2_runtime_expansion_tests();
    register_ps2_float_semantics_tests();
    register_ps2_ee_fast_tests();
    register_ps2_keyboard_mouse_tests();
    register_ps2_host_settings_tests();
    register_ps2_read_ahead_tests();
    register_ps2_ee_check_tests();
    register_ps2_key_bindings_tests();
    register_ps2_host_texts_tests();
    register_ps2_shader_cache_tests();
    register_ps2_audio_stream_tests();
    int res = MiniTest::Run();
    std::cout.flush();
    std::cerr.flush();
    std::_Exit(res);
}
