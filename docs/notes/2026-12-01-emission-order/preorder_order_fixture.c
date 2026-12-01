#include "stream_capture_v6.h"

int main(void) {
    sc_writer writer = {0};
    if (!sc_init(&writer)) return 1;

    const int64_t order_payload[] = {0, 3, 0, 2, 1};
    unsigned char record_payload[8 + 4 * SC_RECORD_SIZE] = {0};
    for (size_t i = 0; i < 4; ++i) {
        record_payload[8 + i * SC_RECORD_SIZE] = (unsigned char)(i + 1);
    }
    const sc_nim third = {0, 0};
    const sc_nim order = {4, (uintptr_t)order_payload};
    const sc_nim records = {4, (uintptr_t)record_payload};
    unsigned char output[0xc0] = {0};
    if (!sc_marker(&writer, 1, SC_BEGIN)
            || !sc_preorder(&writer, 1, SC_PREORDER_ENTER, &third, output)) return 2;
    memcpy(output, &order, sizeof order);
    memcpy(output + 0x80, &records, sizeof records);
    if (!sc_preorder(&writer, 1, SC_PREORDER_RETURN, &third, output)
            || !sc_marker(&writer, 1, SC_END)) return 3;

    memset(output, 0, sizeof output);
    if (!sc_marker(&writer, 2, SC_BEGIN)
            || !sc_preorder(&writer, 2, SC_PREORDER_RETURN, &third, output)
            || !sc_marker(&writer, 2, SC_END)) return 4;

    const sc_nim unreadable = {1, 0};
    memcpy(output, &unreadable, sizeof unreadable);
    if (sc_preorder(&writer, 3, SC_PREORDER_RETURN, &third, output)) return 5;
    const sc_nim oversized = {UINT64_MAX, (uintptr_t)order_payload};
    memcpy(output, &oversized, sizeof oversized);
    if (sc_preorder(&writer, 3, SC_PREORDER_RETURN, &third, output)) return 6;
    if (writer.seq != 7) return 7;
    if (BCryptCloseAlgorithmProvider(writer.hash, 0) != 0) return 8;
    return 0;
}
