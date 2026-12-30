#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "gpu_select.h"

static int32_t failures;

#define CHECK(cond)                                                   \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,  \
                    #cond);                                           \
            ++failures;                                               \
        }                                                             \
    } while (0)

static rm_inventory make_inventory(void)
{
    rm_inventory inventory = {0};
    inventory.count = 3;
    inventory.cards[0].gpu_id = 0x100;
    inventory.cards[0].minor_number = 0;
    inventory.cards[1].gpu_id = 0x200;
    inventory.cards[1].minor_number = 1;
    inventory.cards[2].gpu_id = 0x2a000;
    inventory.cards[2].minor_number = 2;
    return inventory;
}

static void check_selection(const nv_gpu_selection *selection,
                            const rm_card_info *expected_card,
                            nv_presentation_mode expected_presentation,
                            const char *expected_source)
{
    CHECK(selection->card == expected_card);
    CHECK(selection->presentation == expected_presentation);
    CHECK(selection->source != nullptr);
    if (selection->source) {
        CHECK(strcmp(selection->source, expected_source) == 0);
    }
}

int32_t main(void)
{
    rm_inventory inventory = make_inventory();
    nv_gpu_selection selection = {0};
    nv_drm_device_info drm_card1 = { .gpu_id = 0x200 };
    nv_drm_device_info drm_missing = { .gpu_id = 0x999 };

    CHECK(nv_gpu_select(nullptr, nullptr, nullptr, &selection) == -EINVAL);
    CHECK(nv_gpu_select(&inventory, nullptr, nullptr, nullptr) == -EINVAL);

    CHECK(nv_gpu_select(&inventory, nullptr, nullptr, &selection) == 0);
    check_selection(&selection, &inventory.cards[0], NV_PRESENTATION_FOREIGN,
                    "first");

    CHECK(nv_gpu_select(&inventory, &drm_card1, nullptr, &selection) == 0);
    check_selection(&selection, &inventory.cards[1],
                    NV_PRESENTATION_SAME_GPU, "drm-fd");

    CHECK(nv_gpu_select(&inventory, &drm_missing, nullptr, &selection) ==
          -ENOENT);
    CHECK(selection.card == nullptr);

    CHECK(nv_gpu_select(&inventory, nullptr, "2", &selection) == 0);
    check_selection(&selection, &inventory.cards[2], NV_PRESENTATION_FOREIGN,
                    "env:minor");

    CHECK(nv_gpu_select(&inventory, &drm_card1, "1", &selection) == 0);
    check_selection(&selection, &inventory.cards[1],
                    NV_PRESENTATION_SAME_GPU, "env:minor");

    CHECK(nv_gpu_select(&inventory, &drm_card1, "2", &selection) == 0);
    check_selection(&selection, &inventory.cards[2],
                    NV_PRESENTATION_OTHER_NVIDIA, "env:minor");

    CHECK(nv_gpu_select(&inventory, nullptr, "0x2a000", &selection) == 0);
    check_selection(&selection, &inventory.cards[2], NV_PRESENTATION_FOREIGN,
                    "env:gpu_id");

    CHECK(nv_gpu_select(&inventory, &drm_card1, "0x200", &selection) == 0);
    check_selection(&selection, &inventory.cards[1],
                    NV_PRESENTATION_SAME_GPU, "env:gpu_id");

    CHECK(nv_gpu_select(&inventory, &drm_card1, "0X2A000", &selection) == 0);
    check_selection(&selection, &inventory.cards[2],
                    NV_PRESENTATION_OTHER_NVIDIA, "env:gpu_id");

    CHECK(nv_gpu_select(&inventory, nullptr, "01", &selection) == 0);
    check_selection(&selection, &inventory.cards[1], NV_PRESENTATION_FOREIGN,
                    "env:minor");

    CHECK(nv_gpu_select(&inventory, &drm_card1, "4294967295", &selection) ==
          -ENOENT);
    CHECK(nv_gpu_select(&inventory, &drm_card1, "0xffffffff", &selection) ==
          -ENOENT);
    CHECK(nv_gpu_select(&inventory, &drm_card1, "7", &selection) == -ENOENT);
    CHECK(nv_gpu_select(&inventory, &drm_card1, "0xdeadbeef", &selection) ==
          -ENOENT);

    {
        static const char *const invalid[] = {
            "", " ", "-1", "+1", "1 ", " 1", "1x", "0x", "0X", "0x10g",
            "0x-1", "abc",
        };
        for (size_t i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
            CHECK(nv_gpu_select(&inventory, &drm_card1, invalid[i],
                                &selection) == -EINVAL);
            CHECK(selection.card == nullptr);
        }
    }

    CHECK(nv_gpu_select(&inventory, &drm_card1, "4294967296", &selection) ==
          -ERANGE);
    CHECK(nv_gpu_select(&inventory, &drm_card1, "999999999999999999999",
                        &selection) == -ERANGE);
    CHECK(nv_gpu_select(&inventory, &drm_card1, "0x100000000", &selection) ==
          -ERANGE);
    CHECK(nv_gpu_select(&inventory, &drm_card1, "0xFFFFFFFFFFFFFFFF",
                        &selection) == -ERANGE);
    CHECK(nv_gpu_select(&inventory, &drm_card1, "0x10000000000000000",
                        &selection) == -ERANGE);
    CHECK(nv_gpu_select(&inventory, &drm_card1, "18446744073709551616",
                        &selection) == -ERANGE);

    {
        rm_inventory empty = {0};
        CHECK(nv_gpu_select(&empty, nullptr, nullptr, &selection) == -ENODEV);
        CHECK(nv_gpu_select(&empty, nullptr, "0", &selection) == -ENOENT);
        empty.count = (size_t)NV_MAX_DEVICES + 1;
        CHECK(nv_gpu_select(&empty, nullptr, nullptr, &selection) == -EINVAL);
    }

    CHECK(strcmp(nv_presentation_mode_name(NV_PRESENTATION_SAME_GPU),
                 "same-gpu") == 0);
    CHECK(strcmp(nv_presentation_mode_name(NV_PRESENTATION_OTHER_NVIDIA),
                 "other-nvidia") == 0);
    CHECK(strcmp(nv_presentation_mode_name(NV_PRESENTATION_FOREIGN),
                 "foreign") == 0);
    CHECK(strcmp(nv_presentation_mode_name((nv_presentation_mode)99),
                 "unknown") == 0);

    if (failures) {
        fprintf(stderr, "va_gpu_select: %d failure(s)\n", failures);
        return 1;
    }
    printf("va_gpu_select: PASS\n");
    return 0;
}
