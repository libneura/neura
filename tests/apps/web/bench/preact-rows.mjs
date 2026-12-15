// Peer for rows.nra. Use keyed child components with local counters and a
// separate parent state for order. Mark only after the DOM has been updated.
import { Component, h, render } from './preact.mjs';

class Row extends Component {
    state = { count: 0 };
    add = () => this.setState(({ count }) => ({ count: count + 1 }));

    shouldComponentUpdate(props, state) {
        return props.id !== this.props.id || state.count !== this.state.count;
    }

    componentDidUpdate() {
        performance.mark('neura:commit-end');
    }

    render({ id }, { count }) {
        return h('li', null, h('span', null, id), ' ',
            h('button', { type: 'button', 'data-key': id, onClick: this.add }, count));
    }
}

class Rows extends Component {
    state = { reversed: false };
    reverse = () => this.setState(({ reversed }) => ({ reversed: !reversed }));

    componentDidUpdate() {
        performance.mark('neura:commit-end');
    }

    render(_, { reversed }) {
        const rows = Array.from({ length: 1000 }, (_, index) => {
            const id = 'r' + (reversed ? 999 - index : index);
            return h(Row, { key: id, id });
        });
        return [h('button', { type: 'button', id: 'reverse', onClick: this.reverse }, 'Reverse'),
            h('ul', { id: 'rows' }, rows)];
    }
}

render(h(Rows), document.getElementById('app'));
