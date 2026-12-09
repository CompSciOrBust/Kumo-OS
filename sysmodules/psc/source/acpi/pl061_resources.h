#pragma once

#include <uacpi/resources.h>
#include <uacpi/namespace.h>

#define PL061_ACPI_ID "ARMH0061"
#define PL061_REGISTER_BYTES 0x420

typedef struct {
    uacpi_u64 base, size;
    uacpi_u32 irq;
    uacpi_u8 pins, active_high;
} Pl061Resources;

static inline int read_pl061_resources(uacpi_namespace_node *node, Pl061Resources *out) {
    uacpi_resources *list = 0;
    Pl061Resources result = {0, 0, 0, 0, 0};
    unsigned memory_count = 0, irq_count = 0;
    if (uacpi_get_current_resources(node, &list) != UACPI_STATUS_OK || !list)
        return 0;
    for (uacpi_resource *r = list->entries; r->type != UACPI_RESOURCE_TYPE_END_TAG; r = UACPI_NEXT_RESOURCE(r)) {
        if (r->type == UACPI_RESOURCE_TYPE_FIXED_MEMORY32) {
            ++memory_count;
            result.base = r->fixed_memory32.address;
            result.size = r->fixed_memory32.length;
        } else if (r->type == UACPI_RESOURCE_TYPE_MEMORY32 && r->memory32.minimum == r->memory32.maximum) {
            ++memory_count;
            result.base = r->memory32.minimum;
            result.size = r->memory32.length;
        } else if (r->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
            irq_count += r->extended_irq.num_irqs;
            if (r->extended_irq.num_irqs == 1 && r->extended_irq.direction == UACPI_CONSUMER &&
                r->extended_irq.triggering == UACPI_TRIGGERING_LEVEL &&
                r->extended_irq.polarity == UACPI_POLARITY_ACTIVE_HIGH &&
                r->extended_irq.sharing == UACPI_EXCLUSIVE && !r->extended_irq.source.length)
                result.irq = r->extended_irq.irqs[0];
        }
    }
    uacpi_free_resources(list);
    if (memory_count != 1 || irq_count != 1 || !result.irq || (result.base & 0xfff) ||
        result.size < PL061_REGISTER_BYTES || result.size > 0x1000)
        return 0;

    /* PL061 has no programmable pulls. Only interpret interrupt settings here. */
    if (uacpi_get_device_resources(node, "_AEI", &list) != UACPI_STATUS_OK || !list)
        return 0;
    for (uacpi_resource *r = list->entries; r->type != UACPI_RESOURCE_TYPE_END_TAG; r = UACPI_NEXT_RESOURCE(r)) {
        if (r->type != UACPI_RESOURCE_TYPE_GPIO_CONNECTION)
            continue;
        const uacpi_resource_gpio_connection *gpio = &r->gpio_connection;
        if (gpio->type != UACPI_GPIO_CONNECTION_INTERRUPT || gpio->intr.triggering != UACPI_TRIGGERING_EDGE ||
            gpio->intr.sharing != UACPI_EXCLUSIVE || gpio->pin_table_length != 1 || gpio->pin_table[0] >= 8 ||
            gpio->intr.polarity > UACPI_POLARITY_ACTIVE_LOW || gpio->debounce_timeout)
            continue;
        uacpi_namespace_node *source = 0;
        if (!gpio->source.string || uacpi_namespace_node_resolve_from_aml_namepath(node, gpio->source.string, &source) != UACPI_STATUS_OK ||
            source != node)
            continue;
        unsigned pin = gpio->pin_table[0];
        uacpi_u8 bit = (uacpi_u8)(1u << pin);
        if (result.pins & bit) {
            uacpi_free_resources(list);
            return 0;
        }
        result.pins |= bit;
        if (gpio->intr.polarity == UACPI_POLARITY_ACTIVE_HIGH)
            result.active_high |= bit;
    }
    uacpi_free_resources(list);
    if (!result.pins)
        return 0;
    *out = result;
    return 1;
}
