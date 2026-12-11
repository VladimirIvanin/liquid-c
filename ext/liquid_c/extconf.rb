# frozen_string_literal: true

require "mkmf"
$defs << "-DLIQUID_C_TEST_ALLOC_FAILURES" if ENV["LIQUID_C_TEST_ALLOC_FAILURES"] == "true"
$CFLAGS << " -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers"
append_cflags("-fvisibility=hidden")
# In Ruby 2.6 and earlier, the Ruby headers did not have struct timespec defined
valid_headers = RbConfig::CONFIG["host_os"] !~ /linux/ || Gem::Version.new(RUBY_VERSION) >= Gem::Version.new("2.7")
pedantic = !ENV["LIQUID_C_PEDANTIC"].to_s.empty?
if pedantic && valid_headers
  $CFLAGS << " -Werror"
end
if ENV["DEBUG"] == "true"
  append_cflags("-fbounds-check")
  CONFIG["optflags"] = " -O0"
  # Hack to enable assertions since ruby/assert.h disables assertions unless
  # Ruby was compiled with -DRUBY_DEBUG.
  # https://github.com/ruby/ruby/blob/9e678cdbd054f78576a8f21b3f97cccc395ade22/include/ruby/assert.h#L36-L41
  $CFLAGS << (RUBY_ENGINE == "ruby" ? " -DRUBY_DEBUG" : " -DNDEBUG")
elsif ENV["LIQUID_C_CHECKED"] == "true"
  # Optimized build that keeps assert() for CI and sanitizer runs.
else
  $CFLAGS << " -DNDEBUG"
end

have_func "rb_autoload_p"
have_func "st_memsize", "ruby/st.h"
have_func("rb_method_basic_definition_p") if RUBY_ENGINE == "ruby"
["rb_gc_count", "rb_method_call", "rb_obj_init_copy", "rb_str_to_dbl", "rb_big_lshift", "rb_big_or"].each do |function|
  have_func(function)
end
unless have_func("ruby_stack_check")
  $defs << "-D_GNU_SOURCE" if RbConfig::CONFIG["host_os"].include?("linux")
  unless have_func("pthread_getattr_np(pthread_self(), &(pthread_attr_t){0})", "pthread.h") ||
      have_func("pthread_get_stackaddr_np(pthread_self())", "pthread.h")
    abort("Native stack bounds are unavailable on this platform")
  end
end
# Optional MRI symbols must resolve in the process loading the extension.
if RUBY_ENGINE == "ruby" && have_macro("RTLD_DEFAULT", "dlfcn.h") &&
    (have_func("dlsym", "dlfcn.h") || (have_library("dl", "dlsym") && have_func("dlsym", "dlfcn.h")))
  $defs << "-DLIQUID_HAVE_SHORT_VARIABLE_GUARDS" if RUBY_VERSION.start_with?("3.2.")
end

$warnflags&.gsub!("-Wdeclaration-after-statement", "")
create_makefile("liquid_c")
