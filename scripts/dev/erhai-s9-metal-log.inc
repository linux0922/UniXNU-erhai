/* Read only the one-shot probe's log. Never display arbitrary log text. */
static const char *
erhai_s9_metal_checkpoint(const char *text, size_t length, bool partial_first_line)
{
	static const struct {
		const char *token;
		const char *screen;
	} messages[] = {
		{ "readback verified_bytes=4096", "Metal PASS: 4096 bytes verified" },
		{ "readback mismatch_at=", "Metal FAIL: GPU data mismatch" },
		{ "completion success", "Metal: command completed" },
		{ "completion timeout", "Metal FAIL: completion timeout" },
		{ "completion status=", "Metal FAIL: command completion error" },
		{ "submit returned", "Metal: commit returned" },
		{ "submit begin", "Metal: entering commit" },
		{ "allocate failed", "Metal FAIL: buffer or queue setup" },
		{ "device name=", "Metal: device created" },
		{ "device unavailable", "Metal FAIL: device unavailable" },
		{ "plugin device_creation_failed", "Metal FAIL: plugin could not create a device" },
		{ "plugin load_failed=", "Metal FAIL: bundle load" },
		{ "plugin invalid_factory", "Metal FAIL: plugin entry point missing" },
		{ "plugin missing_private_marker", "Metal FAIL: plugin marker missing" },
		{ "plugin loaded", "Metal: plugin loaded" },
		{ "service missing_iokit_symbols", "Metal FAIL: IOKit symbols missing" },
		{ "service missing_iokit", "Metal FAIL: IOKit load" },
		{ "service unavailable", "Metal FAIL: GPU service unavailable" },
		{ "service found", "Metal: GPU service found" },
		{ "service waiting", "Metal: waiting for GPU service" },
		{ "process started", "Metal: probe started" },
	};
	static const char prefix[] = "METAL_SMOKE stage=";
	const char *screen = NULL;
	while (length) {
		const char *newline = memchr(text, '\n', length);
		if (!newline) break;
		const size_t line = (size_t)(newline - text);
		if (!partial_first_line && line >= sizeof(prefix) - 1 &&
		    memcmp(text, prefix, sizeof(prefix) - 1) == 0) {
			const char *value = text + sizeof(prefix) - 1;
			const size_t value_size = (size_t)(newline - value);
			for (size_t i = 0; i < sizeof(messages) / sizeof(messages[0]); ++i) {
				const char *token = messages[i].token;
				const size_t size = strlen(token);
				if (value_size >= size && memcmp(value, token, size) == 0 &&
				    (value_size == size || value[size] == ' ' || token[size - 1] == '=')) {
					if (!screen || strcmp(token, "device unavailable") != 0 ||
					    strncmp(screen, "Metal FAIL:", 11) != 0) {
						screen = messages[i].screen;
					}
					break;
				}
			}
		}
		partial_first_line = false;
		text = newline + 1;
		length -= line + 1;
	}
	return screen;
}

static const char *
erhai_s9_metal_read_checkpoint(void)
{
	static const char directory[] = "/private/var/tmp/erhai-s9-metal-smoke-private";
	const vfs_context_t context = vfs_context_kernel();
	vnode_t parent = NULL;
	if (vnode_lookup(directory, VNODE_LOOKUP_NOFOLLOW, &parent, context)) return NULL;

	struct vnode_attr attr;
	VATTR_INIT(&attr);
	VATTR_WANTED(&attr, va_uid);
	VATTR_WANTED(&attr, va_mode);
	vnode_t file = NULL;
	if (vnode_vtype(parent) == VDIR && vnode_getattr(parent, &attr, context) == 0 &&
	    VATTR_IS_SUPPORTED(&attr, va_uid) && VATTR_IS_SUPPORTED(&attr, va_mode) &&
	    attr.va_uid == 0 && (attr.va_mode & 0777) == 0700) {
		vnode_lookupat("stderr.log", VNODE_LOOKUP_NOFOLLOW | VNODE_LOOKUP_NOCROSSMOUNT,
		    &file, context, parent);
	}
	vnode_put(parent);
	if (!file) return NULL;

	VATTR_INIT(&attr);
	VATTR_WANTED(&attr, va_uid);
	VATTR_WANTED(&attr, va_mode);
	VATTR_WANTED(&attr, va_nlink);
	VATTR_WANTED(&attr, va_data_size);
	const char *screen = NULL;
	if (vnode_vtype(file) == VREG && vnode_getattr(file, &attr, context) == 0 &&
	    VATTR_IS_SUPPORTED(&attr, va_uid) && VATTR_IS_SUPPORTED(&attr, va_mode) &&
	    VATTR_IS_SUPPORTED(&attr, va_nlink) && VATTR_IS_SUPPORTED(&attr, va_data_size) &&
	    attr.va_uid == 0 && (attr.va_mode & 022) == 0 && attr.va_nlink == 1 &&
	    attr.va_data_size <= 1024 * 1024) {
		char log[2048];
		const int amount = attr.va_data_size < sizeof(log) ? (int)attr.va_data_size : sizeof(log);
		const off_t offset = (off_t)(attr.va_data_size - amount);
		int residual = amount;
		if (amount && vn_rdwr(UIO_READ, file, log, amount, offset, UIO_SYSSPACE, 0,
		    vfs_context_ucred(context), &residual, NULL) == 0 &&
		    residual >= 0 && residual <= amount) {
			screen = erhai_s9_metal_checkpoint(log, (size_t)(amount - residual), offset != 0);
		}
	}
	vnode_put(file);
	return screen;
}
