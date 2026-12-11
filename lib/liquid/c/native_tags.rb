# frozen_string_literal: true

module Liquid
  module C
    module NativeTags
      root = File.join(Gem.loaded_specs.fetch("liquid").full_gem_path, "lib", "liquid")
      specifications = {
        condition: {
          Liquid::If => [:parse_binary_comparisons, :parse_comparison, :parse_expression],
          Liquid::Condition => [:initialize, :and, :or],
          Liquid::Condition.singleton_class => [:parse_expression],
        },
        for: { Liquid::For => [:set_attribute, :parse_expression] },
        expression: { Liquid::Tag => [:parse_expression] },
      }
      GUARDS = specifications.transform_values do |owners|
        owners.flat_map do |owner, names|
          names.map do |name|
            method = owner.instance_method(name)
            standard = method.original_name == name && method.source_location&.first&.start_with?(root + "/")
            [owner, name, method, standard].freeze
          end
        end.freeze
      end.freeze
      CONDITION_CLASS = Liquid::Condition
      CONSTRUCTORS = [:new, :allocate].map { |name| [name, CONDITION_CLASS.method(name)].freeze }.freeze

      class << self
        def compatible?(object, kind)
          GUARDS.fetch(kind).all? do |owner, name, expected, standard|
            standard && owner.instance_method(name) == expected &&
              (kind == :expression || !object.is_a?(owner) || object.method(name).unbind == expected)
          end && (kind != :condition || Liquid::Condition.equal?(CONDITION_CLASS) &&
            CONSTRUCTORS.all? do |name, expected|
              expected.source_location.nil? && expected.owner == Class && expected.original_name == name &&
                CONDITION_CLASS.method(name) == expected
            end)
        end

        def try_tag_header(object, markup, kind)
          result = parse(object, markup, kind)
          return unless result

          context = object.instance_variable_get(:@parse_context)
          payload = NativeParser.commit_tag(context, result, kind)
          [payload]
        end

        def try_case_expression(object, markup)
          return if ENV["LIQUID_C_NATIVE_CASE"] == "false"

          result = parse(object, markup, :expression)
          [NativeParser.commit_tag(object.instance_variable_get(:@parse_context), result, :case)] if result
        end

        def parse(object, markup, kind)
          return if Liquid::C.native_parser_tracing?

          context = object.instance_variable_get(:@parse_context)
          return if ENV["LIQUID_C_NATIVE_TAGS"] == "false" || context.instance_variable_get(:@error_mode) != :strict
          return unless Liquid::C.instance_variable_get(:@enabled)
          return if context.instance_variable_get(:@liquid_c_nodes_disabled)
          return unless Liquid::C.native_frontend_candidate?(markup)
          return unless compatible?(object, kind)

          result = NativeParser.tag_payload(markup, context, kind)
          return unless result && compatible?(object, kind)

          result
        end

        private

        def register_warn_tags(root)
          return unless Liquid::VERSION == "5.14.0" && Liquid::C.respond_to?(:native_register_warn_tag, true)

          reader = Module.instance_method(:instance_method)
          return unless reader.owner == Module && reader.original_name == :instance_method &&
            reader.source_location.nil?

          constants = warn_parser_constants
          return unless constants

          [:If, :For, :Assign].each_with_index do |name, index|
            next if Liquid.autoload?(name, false) || !Liquid.const_defined?(name, false)

            tag = Liquid.const_get(name, false)
            specs, tag_constants = warn_tag_specs(tag, name, root)
            next unless specs

            originals = specs.map do |owner, method_name, defining_owner, path, _public_call|
              method = reader.bind_call(owner, method_name)
              expected_path = path == "../c.rb" ? File.expand_path(path, __dir__) : path && File.join(root, path)
              break unless method.owner == defining_owner && method.original_name == method_name &&
                method.source_location&.first == expected_path

              [owner, method_name, method].freeze
            rescue NameError
              break
            end
            next unless originals

            methods = specs.map do |owner, method_name, _defining_owner, _path, public_call|
              [owner, method_name, public_call]
            end
            validator = -> {
              originals.all? do |owner, method_name, expected|
                reader.bind_call(owner, method_name) == expected
              end
            }
            Liquid::C.__send__(:native_register_warn_tag, index, tag, methods, validator, constants + tag_constants)
          end
        end

        def warn_parser_constants
          lexer = Liquid::Lexer
          lexer_extras = [:NUMBER_LITERAL, :NUMBER_TABLE, :SINGLE_COMPARISON_TOKENS, :COMPARISON_CONTAINS]
          constants = NativeParser::CONSTANT_GUARDS.filter_map do |owner, name, value, standard, _snapshot|
            next unless owner == lexer && lexer_extras.include?(name)
            return nil unless standard

            [owner, name, value, true]
          end
          return unless constants.size == lexer_extras.size

          constants.concat(lexer_extras.map { |name| [lexer.singleton_class, name, nil, false] })
          constants
        end

        def warn_tag_specs(tag, name, root)
          file = "tags/#{name.to_s.downcase}.rb"
          switching = Liquid::ParserSwitching
          tag_singleton = Liquid::Tag.singleton_class
          singleton = tag.singleton_class
          specs = [
            [singleton, :parse, tag_singleton, "tag.rb", false],
            [singleton, :new, tag_singleton, nil, false],
            [singleton, :allocate, Class, nil, true],
            [tag, :initialize, tag, file, false],
            [tag, :parse_context, Liquid::Tag, "tag.rb", false],
            [tag, :parse_with_selected_parser, switching, "parser_switching.rb", false],
            [tag, :strict2_parse_with_error_context, switching, "parser_switching.rb", false],
            [tag, :strict2_parse, tag, file, false],
            [Liquid::Tag, :initialize, Liquid::Tag, "tag.rb", false],
            [Liquid::ParseContext, :line_number, Liquid::ParseContext, "parse_context.rb", true],
          ]
          constants = [[Liquid, name, tag, true]]
          if name == :Assign
            return if tag.autoload?(:Syntax, false)
            return unless tag.const_source_location(:Syntax, false)&.first == File.join(root, file)

            syntax = tag.const_get(:Syntax, false)
            return unless syntax.is_a?(Regexp) && syntax.frozen?

            variable = Liquid::Variable
            specs.push(
              [variable.singleton_class, :new, Class, nil, true],
              [variable.singleton_class, :allocate, Class, nil, true],
              [variable, :initialize, variable, "variable.rb", false],
              [variable, :strict_parse_with_error_mode_fallback, switching, "parser_switching.rb", false],
              [variable, :strict_parse_with_error_context, switching, "parser_switching.rb", false],
              [variable, :strict2_mode?, switching, "parser_switching.rb", false],
              [variable, :strict_parse, variable, "../c.rb", false],
              [variable, :liquid_c_native_parse, variable, nil, false],
            )
            constants.push(
              [tag, :Syntax, syntax, true],
              [tag, :Variable, nil, false],
              [tag, :Regexp, nil, nil],
              [Liquid, :Regexp, nil, false],
              [Object, :Regexp, Regexp, true],
            )
          else
            specs.push(
              [tag, :strict_parse, tag, file, false],
              [Liquid::Block, :initialize, Liquid::Block, "block.rb", false],
            )
            if name == :If
              condition_singleton = CONDITION_CLASS.singleton_class
              [:parse_expression, :push_block, :parse_binary_comparisons, :parse_comparison].each do |method_name|
                specs << [tag, method_name, tag, file, false]
              end
              specs.push(
                [condition_singleton, :new, Class, nil, true],
                [condition_singleton, :allocate, Class, nil, true],
                [condition_singleton, :parse_expression, condition_singleton, "condition.rb", true],
              )
              [:initialize, :and, :or].each do |method_name|
                specs << [CONDITION_CLASS, method_name, CONDITION_CLASS, "condition.rb", false]
              end
              constants.push([Liquid, :Condition, CONDITION_CLASS, true], [tag, :Condition, nil, false])
            else
              specs.push(
                [tag, :parse_expression, Liquid::Tag, "tag.rb", false],
                [tag, :set_attribute, tag, file, false],
              )
            end
          end
          [specs, constants]
        end
      end

      register_warn_tags(root)
    end
  end
end
