# frozen_string_literal: true

require "test_helper"

class NativeTagsTest < Minitest::Test
  def test_conditions_keep_the_ruby_tree_and_method_literals
    [
      "x",
      "x == 1",
      "x contains 'a'",
      "x == empty or y != blank and z",
      "(1..3) contains x",
      "obj[key].first >= 1",
      "product#{".child" * 40}.value == 1",
      "true and false or true",
    ].each do |expression|
      source = "{% if #{expression} %}yes{% else %}no{% endif %}"
      stats = {}
      native = Liquid::Template.parse(source, error_mode: :strict, native_parser_stats: stats)
      ruby = Liquid::Template.parse(source, error_mode: :strict, disable_liquid_c_nodes: true)
      left = native.root.nodelist.first.blocks.first
      right = ruby.root.nodelist.first.blocks.first
      assert_equal(condition_snapshot(right), condition_snapshot(left), expression)
      assert_nil(stats[:accepted_condition], expression)
      [{}, { "x" => 1, "y" => [], "z" => true }, { "x" => "a", "obj" => { "a" => [2] }, "key" => "a" }].each do |values|
        assert_equal(ruby.render(values), native.render(values), expression)
      end
    end
  end

  def test_for_header_fields_and_continuation_cache_match_ruby
    [
      "i in values",
      "i in (1..4) reversed limit: 2",
      "i in values offset: continue limit: count",
      "i in obj[ key ] , offset: start, limit: 2",
      "i in values limit: 2 limit: 1",
      "i in 'a b'",
      "i in product#{".child" * 40}.values",
    ].each do |header|
      source = "{% for #{header} %}{{ i }}{% else %}empty{% endfor %}"
      stats = {}
      native = Liquid::Template.parse(source, error_mode: :strict, native_parser_stats: stats)
      ruby = Liquid::Template.parse(source, error_mode: :strict, disable_liquid_c_nodes: true)
      left = native.root.nodelist.first
      right = ruby.root.nodelist.first
      fields = [:@variable_name, :@collection_name, :@name, :@reversed, :@from, :@limit]
      assert_equal(
        fields.map { |name| expression_snapshot(right.instance_variable_get(name)) },
        fields.map { |name| expression_snapshot(left.instance_variable_get(name)) },
        header,
      )
      assert_nil(stats[:accepted_for], header)
      values = { "values" => [1, 2, 3], "count" => 2, "start" => 1, "key" => "a", "obj" => { "a" => [4, 5] } }
      assert_equal(ruby.render(values), native.render(values), header)
    end
    cache = {}
    Liquid::Template.parse(
      "{% for i in values offset: continue %}{{ i }}{% endfor %}",
      error_mode: :strict,
      expression_cache: cache,
    )
    refute_includes(cache.keys, "continue")
  end

  def test_condition_constructor_hooks_disable_the_native_frontend
    original = Liquid::Condition.instance_method(:initialize)
    calls = 0
    Liquid::Condition.define_method(:initialize) do |*args|
      calls += 1
      original.bind_call(self, *args)
    end
    stats = {}
    assert_equal("yes", Liquid::Template.parse(
      "{% if true %}yes{% endif %}",
      error_mode: :strict,
      native_parser_stats: stats,
    ).render!)
    assert_equal(1, calls)
    refute(stats.key?(:accepted_condition))
  ensure
    Liquid::Condition.define_method(:initialize, original) if original
  end

  def test_for_attribute_hooks_are_called
    original = Liquid::For.instance_method(:set_attribute)
    calls = []
    Liquid::For.define_method(:set_attribute) do |key, expression, **options|
      calls << key
      original.bind_call(self, key, expression, **options)
    end
    assert_equal("1", Liquid::Template.parse(
      "{% for i in (1..4) limit: 1 %}{{ i }}{% endfor %}",
      error_mode: :strict,
    ).render!)
    assert_equal(["limit"], calls)
  ensure
    Liquid::For.define_method(:set_attribute, original) if original
    Liquid::For.send(:private, :set_attribute) if original
  end

  def test_case_deep_lookup_preserves_its_tree_and_cache
    expression = "product#{".child" * 40}.value"
    value = { "value" => 2 }
    40.times { value = { "child" => value } }
    source = "{% case #{expression} %}{% when 2 %}yes{% else %}no{% endcase %}" * 2
    stats = {}
    native = Liquid::Template.parse(source, error_mode: :strict, native_parser_stats: stats)
    ruby = Liquid::Template.parse(source, error_mode: :strict, disable_liquid_c_nodes: true)
    assert_equal("yesyes", native.render!("product" => value))
    assert_equal(
      expression_snapshot(ruby.root.nodelist.first.left),
      expression_snapshot(native.root.nodelist.first.left),
    )
    assert_nil(stats[:accepted_case])
    assert_same(native.root.nodelist.first.left, native.root.nodelist.last.left)
  end

  def test_warn_headers_preserve_ruby_nodes_branches_and_cache_identity
    source = "first\n{% for item in values reversed limit: 2 offset: continue %}" \
      "{% if item.visible == true and item.visible %}{% assign title = item.title | upcase  %}{{ title }}" \
      "{% elsif item.visible %}elsif{% else %}hidden{% endif %}{% else %}empty{% endfor %}"
    cache = { "2" => 2 }
    native = Liquid::Template.parse(source, error_mode: :warn, line_numbers: true, expression_cache: cache)
    ruby_cache = { "2" => 2 }
    ruby = Liquid::Template.parse(
      source, error_mode: :warn, line_numbers: true, expression_cache: ruby_cache, disable_liquid_c_nodes: true
    )
    left = native.root.nodelist.grep(Liquid::For).first
    right = ruby.root.nodelist.grep(Liquid::For).first
    assert_equal(right.instance_variables, left.instance_variables)
    fields = [:@variable_name, :@collection_name, :@name, :@reversed, :@from, :@limit]
    assert_equal(
      fields.map { |key| expression_snapshot(right.instance_variable_get(key)) },
      fields.map { |key| expression_snapshot(left.instance_variable_get(key)) },
    )
    assert_same(cache.fetch("values"), left.collection_name)
    assert_equal(ruby_cache.keys, cache.keys)

    left_if = left.nodelist.first.nodelist.grep(Liquid::If).first
    right_if = right.nodelist.first.nodelist.grep(Liquid::If).first
    assert_equal(right_if.blocks.map(&:class), left_if.blocks.map(&:class))
    assert_equal(
      right_if.blocks.map { |node| condition_snapshot(node) },
      left_if.blocks.map { |node| condition_snapshot(node) },
    )
    first, second = left_if.blocks
    assert_same(right_if.blocks.first.operator, first.operator)
    assert_same(cache.fetch("item.visible"), first.left)
    assert_same(first.left, first.child_condition.left)
    assert_same(first.left, second.left)

    left_assign = first.attachment.nodelist.grep(Liquid::Assign).first
    right_assign = right_if.blocks.first.attachment.nodelist.grep(Liquid::Assign).first
    assert_instance_of(Liquid::Variable, left_assign.from)
    assert_equal(right_assign.to, left_assign.to)
    assert_equal(right_assign.from.raw, left_assign.from.raw)
    assert_equal(right_assign.from.line_number, left_assign.from.line_number)
    assert_equal(right_assign.from.filters, left_assign.from.filters)
    assert_same(cache.fetch("item.title"), left_assign.from.name)
    values = { "values" => [{ "visible" => true, "title" => "yes" }, { "visible" => false }] }
    assert_equal(ruby.render!(values), native.render!(values))
    left_assign.from.filters << ["append", ["!"]]
    assert_equal("first\nhiddenYES!", native.render!(values))
  end

  def test_unsupported_warn_headers_keep_diagnostics_and_cache_order
    [
      "{% if x == %}yes{% endif %}",
      "{% if x and y %}yes{% endif %}",
      "{% if x == blank or y %}yes{% endif %}",
      "{% for item in values limit: %}{{ item }}{% endfor %}",
      "{% for item in values offset: start limit: count %}{{ item }}{% endfor %}",
      "{% for item in obj[ key ] %}{{ item }}{% endfor %}",
      "{% assign result = item.name | append: suffix %}{{ result }}",
      *["result", "result-name", "result?", "result.name", "result[0]", "result[0]?", "contains", "123"].map do |target|
        "{% assign #{target} = 'value' %}ok"
      end,
    ].each do |source|
      [:warn, :strict, :strict2].each do |mode|
        compare_header_outcomes(source, mode)
      end
    end
  end

  def test_warn_tag_uses_registered_class_after_a_custom_tag
    replacement = Class.new(Liquid::Tag) do
      def render(_context)
        "replacement"
      end
    end
    switch = Class.new(Liquid::Tag) do
      define_method(:parse) { |_tokens| parse_context.environment.register_tag("if", replacement) }
    end
    environment = Liquid::Environment.new
    environment.register_tag("switch_if", switch)
    template = Liquid::Template.parse(
      "{% if true %}first{% endif %}{% switch_if %}{% if true %}", environment: environment, error_mode: :warn
    )
    assert_equal("firstreplacement", template.render!)
    assert_instance_of(replacement, template.root.nodelist.last)
  end

  def test_warn_rechecks_parser_wrapper_after_ruby_reentry_and_gc
    original = Liquid::If.instance_method(:parse_with_selected_parser)
    calls = []
    installed = false
    change = Class.new(Liquid::Tag) do
      define_method(:parse) do |_tokens|
        Liquid::Template.parse("{% for item in items %}{% endfor %}", error_mode: :warn)
        GC.start
        Liquid::If.define_method(:parse_with_selected_parser) do |markup|
          calls << markup.strip
          original.bind_call(self, markup)
        end
        installed = true
      end
    end
    environment = Liquid::Environment.build { |env| env.register_tag("change_if", change) }
    template = Liquid::Template.parse(
      "{% if true %}first{% change_if %}{% endif %}{% if true %}second{% elsif false %}third{% endif %}",
      error_mode: :warn,
      environment: environment,
    )
    assert_equal(["true", "false"], calls)
    assert_equal("firstsecond", template.render!)
  ensure
    Liquid::If.remove_method(:parse_with_selected_parser) if installed
  end

  def test_warn_delivers_private_constructor_error_and_lexical_constant_hooks
    singleton = Liquid::Variable.singleton_class
    singleton.send(:private, :new)
    hidden = true
    error = assert_raises(NoMethodError) do
      Liquid::Template.parse("{% assign target = item.title %}", error_mode: :warn)
    end
    assert_equal(:new, error.name)
    singleton.remove_method(:new)
    hidden = false

    calls = []
    substitute = Class.new(Liquid::Variable) do
      define_method(:initialize) do |markup, parse_context|
        calls << markup
        super(markup, parse_context)
      end
    end
    Liquid::Assign.const_set(:Variable, substitute)
    template = Liquid::Template.parse("{% assign target = item.title %}{{ target }}", error_mode: :warn)
    assert_equal(["item.title "], calls)
    assert_instance_of(substitute, template.root.nodelist.grep(Liquid::Assign).first.from)
  ensure
    singleton.remove_method(:new) if hidden
    Liquid::Assign.send(:remove_const, :Variable) if substitute
  end

  def test_warn_observes_shadowed_lexer_constants
    lexer = Liquid::Lexer.singleton_class
    lexer.const_set(:SPECIAL_TABLE, [].freeze)
    compare_header_outcomes("{% if item.visible %}yes{% endif %}", :warn)
  ensure
    lexer.send(:remove_const, :SPECIAL_TABLE)
  end

  def test_custom_tag_observes_the_shared_scanner_after_output_and_headers
    observer = Class.new(Liquid::Tag) do
      def initialize(tag_name, markup, context)
        super
        scanner = context.instance_variable_get(:@string_scanner)
        @observation = [scanner.string.dup, scanner.pos]
      end

      def render(_context)
        @observation.inspect
      end
    end
    environment = Liquid::Environment.build do |env|
      env.register_tag("observe", observer)
      env.register_tag("echo", observer)
    end
    examples = {
      "{{ plain }}{% observe %}" => ["plain", 1],
      "{{ obj.b }}{%- observe -%}" => ["obj.b", 1],
      "{{ obj.b }}{% liquid\n observe\n%}" => ["obj.b", 1],
      "{{ plain }}{% echo %}" => ["plain", 1],
      "{% if plain %}{% endif %}{% observe %}" => ["plain", 1],
      "{% for x in obj.a %}{% endfor %}{% observe %}" => ["obj.a", 1],
      "{% if obj.a %}{{ plain }}{% observe %}{% endif %}" => ["plain", 1],
    }

    [:warn, :strict].each do |mode|
      examples.each do |source, expected|
        template = Liquid::Template.parse(source, environment: environment, error_mode: mode)
        assert_equal(expected.inspect, template.render!("obj" => { "a" => [1] }), source)
      end
    end

    environment = Liquid::Environment.build do |env|
      env.tags.default_proc = ->(_tags, name) { observer if name == "alias" }
    end
    template = Liquid::Template.parse("{{ plain }}{% alias %}", environment: environment, error_mode: :warn)
    assert_equal(["plain", 1].inspect, template.render!)
  end

  def test_warn_assignment_defers_to_the_previous_parser_for_a_private_filter_constant
    skip unless Liquid::C.respond_to?(:native_warn_tag_counts, true)

    before = Liquid::C.send(:native_warn_tag_counts)
    original = ENV["LIQUID_C_NATIVE_TAGS"]
    Liquid::Const.private_constant(:EMPTY_ARRAY)
    parse = lambda do
      Liquid::Template.parse(
        "{% assign target = item.title | upcase %}",
        error_mode: :warn,
      ).root.nodelist.first.from.filters
    rescue NameError => error
      error.name
    end
    actual = parse.call
    ENV["LIQUID_C_NATIVE_TAGS"] = "false"
    assert_equal(parse.call, actual)
    assert_equal(before, Liquid::C.send(:native_warn_tag_counts))
  ensure
    if defined?(parse) && parse
      ENV["LIQUID_C_NATIVE_TAGS"] = original
      Liquid::Const.public_constant(:EMPTY_ARRAY)
    end
  end

  def test_warn_speculation_defers_cache_publication_until_after_gc_and_reentry
    skip unless Liquid::C.respond_to?(:native_warn_tag_test_callback=, true)

    # Restoring For#set_attribute in an earlier test changes its method entry.
    # Start a fresh snapshot epoch before requiring the guarded path.
    GC.start
    cache = {}
    seen = []
    before = Liquid::C.send(:native_warn_tag_counts)
    previous_gc = GC.disable
    Liquid::C.send(:native_warn_tag_test_callback=, lambda do
      seen << cache.keys
      inner = Liquid::Template.parse("{% assign title = item.title %}", error_mode: :warn)
      seen << inner.root.nodelist.first.to
      GC.start
    end)
    outer = Liquid::Template.parse("{% for item in items %}{% endfor %}", error_mode: :warn, expression_cache: cache)
    after = Liquid::C.send(:native_warn_tag_counts)
    assert_equal([[], "title"], seen)
    assert_equal([before[0], before[1], before[2] + 1], after)
    assert_equal(["items"], cache.keys)
    assert_same(cache.fetch("items"), outer.root.nodelist.first.collection_name)
  ensure
    if defined?(previous_gc) && !previous_gc
      GC.enable
    end
    Liquid::C.send(:native_warn_tag_test_callback=, nil) if Liquid::C.respond_to?(:native_warn_tag_test_callback=, true)
  end

  private

  def compare_header_outcomes(source, mode)
    outcomes = [false, true].map do |disabled|
      cache = {}
      begin
        template = Liquid::Template.parse(
          "line\n#{source}",
          error_mode: mode,
          line_numbers: true,
          expression_cache: cache,
          disable_liquid_c_nodes: disabled,
        )
        [
          template.render!,
          template.warnings.map do |error|
            [error.class, error.message, error.line_number]
          end,
          cache.keys,
        ]
      rescue Liquid::SyntaxError => error
        [error.class, error.message, error.line_number, cache.keys]
      end
    end
    assert_equal(outcomes.last, outcomes.first, "#{mode} #{source}")
  end

  def condition_snapshot(condition)
    [
      expression_snapshot(condition.left),
      expression_snapshot(condition.operator),
      expression_snapshot(condition.right),
      condition.instance_variable_get(:@child_relation),
      condition.child_condition && condition_snapshot(condition.child_condition),
    ]
  end

  def expression_snapshot(value)
    case value
    when Liquid::VariableLookup
      [
        :lookup,
        expression_snapshot(value.name),
        value.lookups.map { |entry| expression_snapshot(entry) },
        value.instance_variable_get(:@command_flags),
        value.frozen?,
      ]
    when Liquid::RangeLookup
      [:range, expression_snapshot(value.start_obj), expression_snapshot(value.end_obj), value.frozen?]
    when Liquid::Condition::MethodLiteral
      [:method, value.method_name, value.to_s]
    when String
      [value, value.encoding.name, value.frozen?]
    else
      value
    end
  end
end
