# Compress binary file
# Format is defined by the packer, so its changes must repack the data
$(BUILD_DIR)/%.szp: $(BUILD_DIR)/%.bin $(TOOLS_DIR)/lz4bpack.c
	$(call print,Compressing:,$<,$@)
	$(V)$(LZ4BPACK) $< $@

# convert binary szp to object file
$(BUILD_DIR)/%.szp.o: $(BUILD_DIR)/%.szp
	$(call print,Converting LZ4B to ELF:,$<,$@)
	$(V)$(LD) -r -b binary $< -o $@
