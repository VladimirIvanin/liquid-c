# frozen_string_literal: true

# Run against a separate build configured with LIQUID_C_TEST_ALLOC_FAILURES=true.
require "bundler/setup"
$LOAD_PATH.unshift(ENV.fetch("LIQUID_C_EXTENSION_DIR"))
require "liquid/c"
abort "test allocation hooks are absent" unless Liquid::C.respond_to?(:test_fail_assembler_allocation)

failures = 0
100.times do
  [3, 2].each do |count|
    count.times do |after|
      context = Liquid::ParseContext.new
      context.start_liquid_c_parsing if count == 2
      Liquid::C.test_fail_assembler_allocation(after)
      begin
        count == 3 ? Liquid::C::Expression.strict_parse("value") : Liquid::C::BlockBody.new(context)
        abort("allocation #{after}/#{count} did not fail")
      rescue NoMemoryError
        # The partially constructed TypedData must remain safe for GC/free.
        failures += 1
      ensure
        Liquid::C.test_fail_assembler_allocation(-1)
      end
      GC.start
    end
  end
end
context = Liquid::ParseContext.new
context.start_liquid_c_parsing
body = Liquid::C::BlockBody.allocate
Liquid::C.test_fail_assembler_allocation(1)
begin
  body.send(:initialize, context)
  abort("initial instruction allocation did not fail")
rescue NoMemoryError
  failures += 1
ensure
  Liquid::C.test_fail_assembler_allocation(-1)
end
body.send(:initialize, context)
body.parse(context.new_tokenizer("retry"), context) { |*| }
body.freeze
context.cleanup_liquid_c_parsing
raise "failed block initialization was not retryable" unless body.render(Liquid::Context.new) == "retry"

raise "failed to recover" unless Liquid::Template.parse("{{ value }}").render!("value" => "ok") == "ok"

if Liquid::C.respond_to?(:native_compiled_output_count, true)
  source = "{{ item.title | upcase }}"
  context = Liquid::ParseContext.new(error_mode: :warn)
  context.liquid_c_nodes_disabled?
  context.start_liquid_c_parsing
  body = Liquid::C::BlockBody.new(context)
  tokenizer = context.new_tokenizer(source)
  before = Liquid::C.send(:native_compiled_output_count)
  was_disabled = GC.disable
  # After the first constant buffer and table are allocated, fail before cache publication.
  Liquid::C.test_fail_assembler_allocation(2)
  begin
    body.parse(tokenizer, context) { |*| }
    abort("direct output allocation checkpoint did not fail")
  rescue NoMemoryError
    failures += 1
    raise "failed output published cache entries" unless context.instance_variable_get(:@expression_cache).empty?
    raise "failed output was counted" unless Liquid::C.send(:native_compiled_output_count) == before
  ensure
    Liquid::C.test_fail_assembler_allocation(-1)
    GC.enable unless was_disabled
    context.cleanup_liquid_c_parsing
  end
  GC.verify_compaction_references(toward: :empty)
  was_disabled = GC.disable
  begin
    template = Liquid::Template.parse(source, error_mode: :warn)
    raise "direct compiler did not recover" unless Liquid::C.send(:native_compiled_output_count) == before + 1 &&
      template.render!("item" => { "title" => "ok" }) == "OK"
  ensure
    GC.enable unless was_disabled
  end
end

source = "{% capture result %}{% if value %}{{ value | append: '!' }}" \
  "{% else %}empty{% endif %}{% endcapture %}{{ result }}" * 8
nested_failures = 0
128.times do |after|
  Liquid::C.test_fail_assembler_allocation(after)
  begin
    template = Liquid::Template.parse(source, error_mode: :warn, line_numbers: true)
    raise "incorrect recovery output" unless template.render!("value" => "ok") == "ok!" * 8

    nodes = template.root.nodelist
    raise "missing recovery AST" if nodes.empty?
  rescue NoMemoryError
    nested_failures += 1
  ensure
    Liquid::C.test_fail_assembler_allocation(-1)
  end
  GC.start
end
raise "native allocation paths were not exercised" if nested_failures <= 10
raise "failed to recover native compilation" unless Liquid::Template.parse(
  source,
  error_mode: :warn,
).render!("value" => "ok") == "ok!" * 8

[0, 1].each do |after|
  context = Liquid::ParseContext.new
  context.start_liquid_c_parsing
  first = Liquid::C::BlockBody.new(context)
  first.parse(context.new_tokenizer("first"), context) { |*| }
  first.freeze
  second = Liquid::C::BlockBody.new(context)
  second.parse(context.new_tokenizer("second"), context) { |*| }
  Liquid::C.test_fail_assembler_allocation(after)
  begin
    second.freeze
    abort("document write checkpoint #{after} did not fail")
  rescue NoMemoryError
    # The failed write must leave the logical document unchanged for retry.
    failures += 1
  ensure
    Liquid::C.test_fail_assembler_allocation(-1)
  end
  second.freeze
  context.cleanup_liquid_c_parsing
  render_context = Liquid::Context.new
  raise "first body changed after failed write" unless first.render_to_output_buffer(render_context, +"") == "first"
  raise "failed document write was not retryable" unless second.render_to_output_buffer(render_context, +"") == "second"
end

puts "#{failures + nested_failures} injected allocation failures recovered"
