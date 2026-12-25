/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Hardware access the way monitoring and tuning tools do it. */

static ULONGLONG read_msr(ULONG reg)
{
	ULONG lo, hi;

	asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(reg));
	return (ULONGLONG)hi << 32 | lo;
}

static void write_msr(ULONG reg, ULONGLONG value)
{
	asm volatile("wrmsr" : : "c"(reg), "a"((ULONG)value), "d"((ULONG)(value >> 32)));
}

static ULONG port_read(USHORT port, ULONG size)
{
	/* what is above the result must stay */
	ULONG value = 0xaaaaaaaa;

	if (size == 1)
		asm volatile("inb %%dx,%%al" : "+a"(value) : "d"(port));
	else if (size == 2)
		asm volatile("inw %%dx,%%ax" : "+a"(value) : "d"(port));
	else
		asm volatile("inl %%dx,%%eax" : "+a"(value) : "d"(port));
	return value;
}

static void port_write(USHORT port, ULONG size, ULONG value)
{
	if (size == 1)
		asm volatile("outb %%al,%%dx" : : "a"(value), "d"(port));
	else if (size == 2)
		asm volatile("outw %%ax,%%dx" : : "a"(value), "d"(port));
	else
		asm volatile("outl %%eax,%%dx" : : "a"(value), "d"(port));
}

static NTSTATUS hardware(struct hardware *hw)
{
	PHYSICAL_ADDRESS address = { .QuadPart = hw->address };
	ULONG data = 0, len;
	void *map;

	switch (hw->op) {
	case HW_MSR_READ:
		hw->value = read_msr(hw->address);
		return STATUS_SUCCESS;
	case HW_MSR_WRITE:
		write_msr(hw->address, hw->value);
		return STATUS_SUCCESS;
	case HW_PORT_READ:
		hw->value = port_read(hw->address, hw->size);
		return STATUS_SUCCESS;
	case HW_PORT_WRITE:
		port_write(hw->address, hw->size, hw->value);
		return STATUS_SUCCESS;
	case HW_PORT_STRING: {		/* four bytes from one port */
		void *to = &data;
		SIZE_T count = sizeof(data);

		asm volatile("cld; rep insb" : "+D"(to), "+c"(count) : "d"((USHORT)hw->address)
			     : "memory");
		hw->value = data;
		return count || to != &data + 1 ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
	}
	case HW_PCI_READ:
		len = HalGetBusDataByOffset(PCIConfiguration, 0, hw->address >> 16, &data,
					    hw->address & 0xffff, hw->size);
		hw->value = data;
		return len == hw->size ? STATUS_SUCCESS : len ? STATUS_NO_SUCH_DEVICE : STATUS_UNSUCCESSFUL;
	case HW_PCI_WRITE:
		data = hw->value;
		len = HalSetBusDataByOffset(PCIConfiguration, 0, hw->address >> 16, &data,
					    hw->address & 0xffff, hw->size);
		return len == hw->size ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
	case HW_MAP_READ:
	case HW_MAP_WRITE:
		if (!(map = MmMapIoSpace(address, sizeof(ULONG), MmNonCached)))
			return STATUS_UNSUCCESSFUL;
		if (MmGetPhysicalAddress(map).QuadPart != address.QuadPart)
			return STATUS_CONFLICTING_ADDRESSES;
		if (hw->op == HW_MAP_WRITE)
			WRITE_REGISTER_ULONG(map, hw->value);
		hw->value = READ_REGISTER_ULONG(map);
		MmUnmapIoSpace(map, sizeof(ULONG));
		return STATUS_SUCCESS;
	}
	return STATUS_INVALID_PARAMETER;
}
