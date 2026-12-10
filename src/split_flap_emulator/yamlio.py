"""YAML reader shared by scenario and hardware documents."""

import yaml


class UniqueKeyLoader(yaml.SafeLoader):
    """Reject duplicate or non-string keys."""

    def construct_mapping(self, node, deep=False):
        mapping = {}
        for key_node, value_node in node.value:
            key = self.construct_object(key_node, deep=deep)
            if not isinstance(key, str):
                error = "expected a string key"
            elif key in mapping:
                error = f"duplicate key {key!r}"
            else:
                mapping[key] = self.construct_object(value_node, deep=deep)
                continue
            raise yaml.constructor.ConstructorError(None, None, error, key_node.start_mark)
        return mapping
