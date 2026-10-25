# The device key generator with the embedded EFF large wordlist; the same file
# feeds tools/provision.py.
idf_component_register(SRCS "device_key.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES esp_hw_support
                    EMBED_FILES "eff_large_wordlist.txt")
