# frozen_string_literal: true

require "rbconfig"

module Liquid
  module C
    # Method identities are checked on each operation. Startup-only checks miss
    # application reloads, prepend, singleton methods and direct method changes.
    module NativeParser
      source_root = File.join(Gem.loaded_specs.fetch("liquid").full_gem_path, "lib", "liquid")
      native_source = if RUBY_ENGINE == "truffleruby"
        File.join(RbConfig::CONFIG.fetch("prefix"), "lib/truffle/truffle/cext_ruby.rb")
      end
      scanner_sources = if RUBY_ENGINE == "truffleruby"
        [
          File.join(Gem.loaded_specs.fetch("strscan").full_gem_path, "lib/strscan/truffleruby.rb"),
          File.join(RbConfig::CONFIG.fetch("rubylibdir"), "strscan/truffleruby.rb"),
        ]
      else
        []
      end
      native_location = ->(location) { location.nil? || location == native_source }
      specifications = {
        Liquid::Variable => [:ruby_strict_parse, :parse_filterargs, :lax_parse_filter_expressions, :parse_context],
        Liquid::Environment => [:tag_for_name],
        Liquid::ParseContext => [
          :environment,
          :new_parser,
          :safe_parse_expression,
          :parse_expression,
          :error_mode,
          :liquid_c_nodes_disabled?,
        ],
        Liquid::Parser => [:initialize, :expression, :argument, :variable_lookups, :consume, :consume?, :look, :id?],
        Liquid::VariableLookup => [:initialize],
        Liquid::RangeLookup => [:initialize],
        Liquid::Expression.singleton_class => [:parse, :safe_parse, :inner_parse, :parse_number],
        Liquid::Lexer.singleton_class => [:tokenize],
        Liquid::VariableLookup.singleton_class => [:parse],
        Liquid::RangeLookup.singleton_class => [:parse],
        StringScanner => [:scan, :skip, :pos, :pos=, :peek_byte, :scan_byte, :eos?, :string, :string=],
        Integer => [:to_i],
        Array => [:first, :last],
        Liquid::C.singleton_class => [:enabled],
      }
      GUARDS = specifications.flat_map do |owner, names|
        names.map do |name|
          method = owner.instance_method(name)
          location = method.source_location&.first
          standard = if owner == StringScanner
            native_location.call(location) || scanner_sources.include?(location)
          else
            location&.start_with?(source_root + "/")
          end
          if owner == Integer || owner == Array
            internal_source = owner == Integer ? "<internal:numeric>" : "<internal:array>"
            standard = native_location.call(location) || location == internal_source ||
              (RUBY_ENGINE == "truffleruby" && location&.start_with?("<internal:core> "))
          end
          if (owner == Liquid::ParseContext && name == :liquid_c_nodes_disabled?) || owner == Liquid::C.singleton_class
            standard = location == File.expand_path("../c.rb", __dir__)
          end
          expected_name = name == :ruby_strict_parse ? :strict_parse : name
          standard &&= method.original_name == expected_name
          standard &&= method.owner == owner if owner == StringScanner
          [owner, name, method, standard].freeze
        end
      end.freeze
      CONTEXT_GUARDS = GUARDS.select { |owner, *| owner == Liquid::ParseContext }.freeze
      CONSTRUCTORS = [Liquid::VariableLookup, Liquid::RangeLookup, Liquid::Parser].flat_map do |klass|
        [:new, :allocate].map { |name| [klass, name, klass.method(name)].freeze }
      end.freeze
      special_tokens = []
      {
        "|" => :PIPE,
        "." => :DOT,
        ":" => :COLON,
        "," => :COMMA,
        "[" => :OPEN_SQUARE,
        "]" => :CLOSE_SQUARE,
        "(" => :OPEN_ROUND,
        ")" => :CLOSE_ROUND,
        "?" => :QUESTION,
        "-" => :DASH,
      }.each do |byte, name|
        special_tokens[byte.ord] = Liquid::Lexer.const_get(name, false)
      end
      CONSTANT_GUARDS = [
        *Liquid::Expression.constants(false).map { |name| [Liquid::Expression, name] },
        *[:Expression, :Lexer, :VariableLookup, :RangeLookup, :Parser, :ParseContext, :Variable].map do |name|
          [Liquid, name]
        end,
        [Liquid, :Const],
        [Liquid::Const, :EMPTY_ARRAY],
        [Liquid, :VariableParser],
        [Liquid::Variable, :JustTagAttributes],
        [Liquid::VariableLookup, :COMMAND_METHODS],
        *Liquid::Lexer.constants(false).map { |name| [Liquid::Lexer, name] },
      ].map do |owner, name|
        pending_autoload = owner.autoload?(name)
        value = pending_autoload ? nil : owner.const_get(name, false)
        source = owner.const_source_location(name)&.first
        mutable_table = owner == Liquid::Lexer && name == :SPECIAL_TABLE
        standard = !pending_autoload && (source&.start_with?(source_root + "/") || source == File.join(
          File.dirname(source_root),
          "liquid.rb",
        )) &&
          (mutable_table ? value == special_tokens : value.is_a?(Module) || value.frozen?)
        [owner, name, value, standard, mutable_table ? value.dup.freeze : nil].freeze
      end.freeze
      STANDARD_GUARDS = GUARDS.all?(&:last) && CONSTANT_GUARDS.all? { |guard| guard[3] } &&
        CONSTRUCTORS.all? do |_klass, name, method|
          method.source_location.nil? && method.owner == Class && method.original_name == name
        end

      class << self
        def parse(markup, context, variable = nil)
          return record(context, :tracing) if Liquid::C.native_parser_tracing?
          return record(context, :disabled) if ENV["LIQUID_C_NATIVE_PARSER"] == "false"
          return record(context, :disabled) unless Liquid::C.instance_variable_get(:@enabled)

          return record(context, :disabled) if context.instance_variable_get(:@liquid_c_nodes_disabled)
          return record(context, :hooks) if variable && !variable.instance_of?(Liquid::Variable)
          return record(context, :guard_cost) unless Liquid::C.native_frontend_candidate?(markup)
          return record(context, :hooks) unless compatible?(context, variable)
          return record(context, :disabled) if context.liquid_c_nodes_disabled?
          return record(context, :mode) unless [:lax, :warn, :strict].include?(context.error_mode)

          cache = context.instance_variable_get(:@expression_cache)
          # A caller-supplied cache can execute arbitrary Ruby hooks. Preserve
          # its complete key?/[]/[]= protocol through the original parser.
          return record(context, :cache) unless cache.nil? || cache.equal?(false) || cache.instance_of?(Hash)

          result = Liquid::C.native_parse_variable(markup, cache || nil)
          return record(context, :syntax) unless result
          return record(context, :tracing) if Liquid::C.native_parser_tracing?
          return record(context, :hooks) unless compatible?(context, variable)

          name, filters, pending = result
          Liquid::C.native_publish_cache(cache, pending)
          record(context, :accepted)
          [name, filters]
        end

        def tag_payload(markup, context, kind)
          return if ENV["LIQUID_C_NATIVE_TAGS"] == "false"
          return unless Liquid::C.native_frontend_candidate?(markup)
          return unless compatible?(context)
          return if context.liquid_c_nodes_disabled?
          return unless context.error_mode == :strict && compatible?(context)

          cache = context.instance_variable_get(:@expression_cache)
          return unless cache.nil? || cache.equal?(false) || cache.instance_of?(Hash)

          result = Liquid::C.public_send(:"native_parse_#{kind}", markup, cache || nil)
          return unless result && !Liquid::C.native_parser_tracing? && compatible?(context)

          result
        end

        def commit_tag(context, result, kind)
          payload, pending = result
          cache = context.instance_variable_get(:@expression_cache)
          Liquid::C.native_publish_cache(cache, pending)
          record(context, :"accepted_#{kind}")
          payload
        end

        private

        def compatible?(context, variable = nil)
          return false unless context.instance_of?(Liquid::ParseContext)
          return false unless STANDARD_GUARDS
          return false unless CONSTANT_GUARDS.all? do |owner, name, value, standard, snapshot|
            standard && Liquid::C.native_constant_matches?(owner, name, value, snapshot)
          end
          return false unless GUARDS.all? do |owner, name, method, standard|
                                standard && owner.instance_method(name) == method &&
                                  ([
                                    :initialize,
                                    :lax_parse_filter_expressions,
                                  ].include?(name) || owner.public_method_defined?(name))
                              end
          return false unless CONSTRUCTORS.all? do |klass, name, method|
            klass.singleton_class.public_method_defined?(name) &&
              method.source_location.nil? && klass.method(name) == method
          end

          return false unless CONTEXT_GUARDS.all? do |_owner, name, method, _standard|
                                Liquid::C.native_public_method?(context, name) && context.method(name).unbind == method
                              end

          scanner = context.instance_variable_get(:@string_scanner)
          return false if scanner.frozen?
          return false unless GUARDS.all? do |owner, name, method, _standard|
            target = if owner == StringScanner
              scanner
            elsif owner == Liquid::Variable
              variable
            end
            !target || ([:initialize, :lax_parse_filter_expressions].include?(name) ||
              Liquid::C.native_public_method?(target, name)) && target.method(name).unbind == method
          end

          true
        end

        def record(context, reason)
          Liquid::C.native_record_stats(context, reason)
        end
      end

      if STANDARD_GUARDS && Liquid::C.respond_to?(:native_register_short_variable_guards, true)
        # Ranges and bare brackets stay on the original parser.
        original_methods = GUARDS.reject do |owner, _name, _method, _standard|
          owner == Liquid::RangeLookup || owner == Liquid::RangeLookup.singleton_class
        end.freeze
        method_reader = Module.instance_method(:instance_method)
        validate = lambda do
          original_methods.all? { |owner, name, method, _standard| method_reader.bind_call(owner, name) == method }
        end
        method_guards = original_methods.map do |owner, name, _method, _standard|
          [owner, name, ![:initialize, :lax_parse_filter_expressions].include?(name)]
        end
        CONSTRUCTORS.each do |klass, name, _method|
          method_guards << [klass.singleton_class, name, true] unless klass == Liquid::RangeLookup
        end
        shadowed_constants = {
          Liquid => [:StringScanner],
          Liquid::Variable => [:Const],
          Liquid::Parser => [:Lexer, :StringScanner],
          Liquid::ParseContext => [:Parser, :Expression],
          Liquid::Expression => [:VariableLookup],
          Liquid::VariableLookup => [:VariableParser],
        }.flat_map { |owner, names| names.map { |name| [owner, name, nil, false, nil].freeze } }
        # Most tokens are read from the tables. The direct reads of DOTDOT,
        # NUMBER_LITERAL, NUMBER_TABLE, SINGLE_COMPARISON_TOKENS and
        # COMPARISON_CONTAINS only occur on syntax rejected by the short parser.
        lexer_constants = [
          :SPECIAL_TABLE,
          :WHITESPACE_OR_NOTHING,
          :EOS,
          :DOT,
          :DOT_ORD,
          :DASH,
          :TWO_CHARS_COMPARISON_JUMP_TABLE,
          :COMPARISON_JUMP_TABLE,
          :NEXT_MATCHER_JUMP_TABLE,
        ]
        constants = CONSTANT_GUARDS.reject do |owner, name, *|
          (owner == Liquid::Lexer && !lexer_constants.include?(name)) ||
            (owner == Liquid && name == :RangeLookup) ||
            (owner == Liquid::Expression && [:SELF, :RANGES_REGEX].include?(name))
        end
        # Lexer and Expression define these methods on their singleton classes.
        # A constant there shadows the corresponding lexical class constant.
        expression_constants = [:LITERALS, :VariableLookup, :INTEGER_REGEX, :FLOAT_REGEX, :DASH, :DOT, :ZERO, :NINE]
        [[Liquid::Lexer, lexer_constants], [Liquid::Expression, expression_constants]].each do |owner, names|
          singleton = owner.singleton_class
          names.each { |name| constants << [singleton, name, nil, false, nil].freeze }
        end
        constants << [Object, :StringScanner, StringScanner, true, nil].freeze
        constants.concat(shadowed_constants).freeze
        # MRI 3.2 invalidates inline constant caches by name, including when a
        # new constant shadows one in another namespace. Keep a live read site
        # for every guarded name. If the compiler omitted any, use full checks.
        reader = lambda do
          [
            Liquid::Expression::LITERALS,
            Liquid::Expression::INTEGER_REGEX,
            Liquid::Expression::FLOAT_REGEX,
            Liquid::Expression::DASH,
            Liquid::Expression::DOT,
            Liquid::Expression::ZERO,
            Liquid::Expression::NINE,
            Liquid::Lexer::SPECIAL_TABLE,
            Liquid::Lexer::WHITESPACE_OR_NOTHING,
            Liquid::Lexer::EOS,
            Liquid::Lexer::DOT_ORD,
            Liquid::Lexer::TWO_CHARS_COMPARISON_JUMP_TABLE,
            Liquid::Lexer::COMPARISON_JUMP_TABLE,
            Liquid::Lexer::NEXT_MATCHER_JUMP_TABLE,
            Liquid::Variable::JustTagAttributes,
            Liquid::VariableLookup::COMMAND_METHODS,
            Liquid::Const::EMPTY_ARRAY,
            Liquid::VariableParser,
            Liquid::Parser,
            Liquid::ParseContext,
            ::StringScanner,
          ]
        end
        begin
          iseq = RubyVM::InstructionSequence.of(reader) if defined?(RubyVM::InstructionSequence)
          paths = iseq&.to_a&.last&.filter_map { |op, path| path if op == :opt_getconstant_path }
          reader = nil unless paths && (constants.map { |spec| spec[1] } - paths.flatten).empty?
          reader&.call
        rescue NameError
          # A constant may already be private when the extension loads.
          reader = nil
        end
        if method_reader.owner == Module &&
            method_reader.original_name == :instance_method && method_reader.source_location.nil?
          c_source = File.expand_path("../c.rb", __dir__)
          compile_source = File.join(__dir__, "compile_ext.rb")
          compiler_specs = [
            [Liquid::Variable.singleton_class, :c_parse, c_source, true],
            [Liquid::Variable.singleton_class, :new, nil, true, Class],
            [Liquid::Variable.singleton_class, :allocate, nil, true, Class],
            [Liquid::Variable, :initialize, File.join(source_root, "variable.rb"), false],
            [Liquid::Variable, :strict_parse, c_source, true],
            [Liquid::Variable, :liquid_c_native_parse, nil, false],
            [Liquid::Variable, :c_compilable?, c_source, true],
            [Liquid::Variable, :compile_evaluate, compile_source, true],
            [Liquid::Variable, :filters, File.join(source_root, "variable.rb"), true],
            [Liquid::ParseContext, :line_number, File.join(source_root, "parse_context.rb"), true],
            [Liquid::VariableLookup, :compile_evaluate, compile_source, true],
            [Liquid::VariableLookup, :name, File.join(source_root, "variable_lookup.rb"), true],
            [Liquid::VariableLookup, :lookups, File.join(source_root, "variable_lookup.rb"), true],
          ]
          [:strict_parse_with_error_mode_fallback, :strict_parse_with_error_context, :strict2_mode?].each do |name|
            compiler_specs << [
              Liquid::Variable,
              name,
              File.join(source_root, "parser_switching.rb"),
              name != :strict_parse_with_error_context,
              Liquid::ParserSwitching,
            ]
          end
          [
            :add_evaluate_expression,
            :add_find_variable,
            :add_lookup_guard,
            :patch_lookup_guard,
            :add_lookup_command,
            :add_lookup_key,
            :add_filter,
          ].each do |name|
            compiler_specs << [Liquid::C::BlockBody, name, nil, true]
          end
          compiler_originals = compiler_specs.map do |owner, name, path, _public_call, defining_owner|
            method = method_reader.bind_call(owner, name)
            break unless method.owner == (defining_owner || owner) &&
              method.original_name == name && method.source_location&.first == path

            [owner, name, method].freeze
          rescue NameError
            break
          end
          compiler_guards = compiler_specs.map do |owner, name, _path, public_call|
            [owner, name, public_call]
          end if compiler_originals
          validate_compiler = lambda do
            compiler_originals.all? { |owner, name, method| method_reader.bind_call(owner, name) == method }
          end if compiler_originals
          Liquid::C.__send__(
            :native_register_short_variable_guards,
            method_guards,
            constants,
            validate,
            StringScanner,
            compiler_guards,
            validate_compiler,
            reader,
          )
        end
      end
    end
  end
end
